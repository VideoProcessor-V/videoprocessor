// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Camera link K1-5 (F2): the reader hooks only bump atomics; the worker thread owns the Fitter. 10 000 reset requests
// from the "render thread" during fits leave a deterministic, race-free sequence; the single thread drains the queue.
#include "CameraLinkTestSupport.h"
#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/modules/motion/estimation/global_model/CameraReaders.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(CameraFitThreadingTests)
	{
	public:
		TEST_METHOD(TenThousandResetRequestsDuringFitsAreSafeAndResetsAreCoalesced)
		{
			CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			CameraLink::CameraRecordPool pool(rig.Ring());
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::CameraFitWorker worker(producer, rig.Env(&pool, &counters, 8));
			Assert::IsTrue(worker.Start());
			Assert::IsFalse(worker.Start(), L"one thread only");
			// The Indicator reader path: reset hooks run on this thread and only bump an atomic.
			CameraLink::CameraReaderHooks hooks;
			hooks.reset = [&producer]() { producer.NoteReset(); };
			hooks.relatchTiming = [&producer]() { producer.NoteTiming(); };
			int submitted = 0;
			for (int i = 1; i <= 24; ++i)
			{
				rig.PublishInputs(static_cast<uint64_t>(i));
				if (worker.Submit(CameraLinkTest::PanJob(static_cast<uint64_t>(i), 6.0 + i * 0.1)))
					++submitted;
				for (int k = 0; k < 10000 / 24 + 1; ++k)
				{
					hooks.reset();
					hooks.relatchTiming();
				}
				worker.WaitIdle();
				rig.Retire(static_cast<uint64_t>(i) - 1);
			}
			worker.Stop();
			Assert::AreEqual(24, submitted, L"WaitIdle after every pair: nothing dropped");
			Assert::AreEqual(uint64_t(24), counters.fitted.load());
			Assert::AreEqual(uint64_t(24), counters.published.load());
			Assert::IsTrue(counters.resets.load() <= 24, L"resets are coalesced: at most one per fit");
			Assert::IsTrue(counters.resets.load() >= 1);
		}

		TEST_METHOD(ASeparateRunWithTheSameScheduleGivesTheSameHistory)
		{
			uint64_t hashes[2] = { 0, 0 };
			for (int run = 0; run < 2; ++run)
			{
				CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
				CameraLink::CameraRecordPool pool(rig.Ring());
				CameraLink::FitCounters counters;
				CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
				CameraLink::CameraFitWorker worker(producer, rig.Env(&pool, &counters, 8));
				Assert::IsTrue(worker.Start(), L"worker failed to start");
				for (int i = 1; i <= 12; ++i)
				{
					rig.PublishInputs(static_cast<uint64_t>(i));
					if (i == 7)
						producer.NoteReset();
					Assert::IsTrue(worker.Submit(CameraLinkTest::PanJob(static_cast<uint64_t>(i), 6.0 + i * 0.1)),
						L"pan job submission must succeed");
					worker.WaitIdle();
					rig.Retire(static_cast<uint64_t>(i) - 1);
				}
				worker.Stop();
				Assert::AreEqual(uint64_t(12), counters.fitted.load(), L"every submitted pair must be fitted");
				Assert::AreEqual(uint64_t(12), counters.published.load(), L"every fitted pair must be published");
				Assert::AreEqual(uint64_t(1), counters.resets.load(), L"one reset at i == 7");
				hashes[run] = producer.HistoryHash();
			}
			Assert::AreNotEqual(uint64_t(0), hashes[0], L"non-trivial history hash");
			Assert::AreEqual(hashes[0], hashes[1]);
		}

		TEST_METHOD(StopWithQueuedJobsJoinsTheThread)
		{
			CameraLinkTest::Rig rig(2);
			CameraLink::CameraRecordPool pool(rig.Ring());
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			{
				CameraLink::CameraFitWorker worker(producer, rig.Env(&pool, &counters, 8));
				Assert::IsTrue(worker.Start(), L"the worker thread started");
				Assert::IsTrue(worker.Running(), L"Running() is true after Start()");
				for (int i = 1; i <= 4; ++i)
				{
					rig.PublishInputs(static_cast<uint64_t>(i));
					Assert::IsTrue(worker.Submit(CameraLinkTest::PanJob(static_cast<uint64_t>(i), 5.0)), L"a job was queued");
				}
				Assert::AreEqual(static_cast<uint64_t>(4), static_cast<uint64_t>(counters.submitted.load()), L"all four jobs counted as submitted");
				worker.Stop();   // stops and joins with jobs possibly still queued: no crash, no hang
				Assert::IsFalse(worker.Running(), L"Running() is false after Stop()");
				// CE-SUBMIT-AFTER-STOP: no thread drains the queue after Stop, so a Submit is refused (never queued), counted and shown.
				const uint64_t fittedAtStop = counters.fitted.load(), publishedAtStop = counters.published.load();
				const uint64_t submittedAtStop = counters.submitted.load();
				const uint64_t resetGenAtStop = producer.ResetGen();
				for (int i = 5; i <= 7; ++i)
				{
					// W6 fix B2 (waiver-full part 01 item 5): restored from 3b's dropped duplicate (ea769e53d, lost in the 85a52da63
					// merge): a refused Submit keeps no copy of the job, so its field copy dies with the caller's.
					CameraLink::CameraFitJob refused = CameraLinkTest::PanJob(static_cast<uint64_t>(i), 5.0);
					Assert::IsTrue(static_cast<bool>(refused.field), L"precondition: the job carries a field copy");
					const std::weak_ptr<const CameraLink::FieldCopy> weakField = refused.field;
					Assert::IsFalse(worker.Submit(refused), L"Submit after Stop is refused");
					refused.field.reset();
					Assert::IsTrue(weakField.expired(), L"a refused Submit does not retain the job's field copy");
				}
				Assert::IsTrue(producer.ResetGen() != resetGenAtStop, L"a refusal requests a fitter reset: a restarted worker never seeds across the hole");
				Assert::AreEqual(uint64_t(3), counters.refusedAfterStop.load(), L"every refused submit is counted");
				Assert::AreEqual(submittedAtStop, static_cast<uint64_t>(counters.submitted.load()), L"a refused submit is not counted as submitted");
				Assert::AreEqual(uint64_t(0), counters.queueFull.load(), L"refused after stop, not called queue full");
				Assert::AreEqual(size_t(0), worker.Pending(), L"nothing was queued after Stop");
				Assert::IsFalse(worker.Running(), L"a Submit does not restart the thread");
				Assert::AreEqual(fittedAtStop, static_cast<uint64_t>(counters.fitted.load()), L"no job is fitted after Stop");
				Assert::AreEqual(publishedAtStop, static_cast<uint64_t>(counters.published.load()), L"no job is published after Stop");
				Assert::IsTrue(CameraLink::StatusLine(counters).find("3 refused after stop") != std::string::npos,
					L"the refusals are visible in the camera fit status line");
			}   // the destructor after an explicit Stop() is a no-op
		}
		// CE-SUBMIT-AFTER-STOP control: a Submit before Stop is queued and fitted; Start after Stop runs a new thread (Start resets the
		// stop state) and Submit is accepted and fitted again. A never-started worker (deterministic mode) still queues: QueuedHistory.
		TEST_METHOD(SubmitBeforeStopIsFittedAndStartAfterStopAcceptsAgain)
		{
			CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			CameraLink::CameraRecordPool pool(rig.Ring());
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::CameraFitWorker worker(producer, rig.Env(&pool, &counters, 8));
			Assert::IsTrue(worker.Start());
			rig.PublishInputs(1);
			Assert::IsTrue(worker.Submit(CameraLinkTest::PanJob(1, 5.0)), L"a Submit before Stop is queued");
			worker.WaitIdle();
			rig.Retire(0);
			Assert::AreEqual(uint64_t(1), counters.fitted.load(), L"the job before Stop was fitted");
			Assert::AreEqual(uint64_t(1), counters.published.load(), L"and published");
			worker.Stop();
			Assert::IsFalse(worker.Submit(CameraLinkTest::PanJob(2, 5.0)), L"refused while stopped");
			Assert::AreEqual(uint64_t(1), counters.refusedAfterStop.load());
			Assert::IsTrue(worker.Start(), L"the worker restarts after Stop");
			Assert::IsTrue(worker.Running());
			rig.PublishInputs(2);
			Assert::IsTrue(worker.Submit(CameraLinkTest::PanJob(2, 5.0)), L"Start after Stop accepts again");
			worker.WaitIdle();
			rig.Retire(1);
			worker.Stop();
			Assert::AreEqual(uint64_t(2), counters.submitted.load(), L"the two accepted jobs");
			Assert::AreEqual(uint64_t(2), counters.fitted.load(), L"the job after the restart was fitted");
			Assert::AreEqual(uint64_t(2), counters.published.load(), L"and published");
			Assert::AreEqual(uint64_t(1), counters.refusedAfterStop.load(), L"only the stopped-time submit was refused");
			Assert::IsTrue(CameraLink::StatusLine(counters).find("1 refused after stop") != std::string::npos);
		}
		// Resets and relatches are stamped into the job at SUBMIT: a reset requested between two queued jobs applies before the
		// second job's Fit, whenever the worker gets to the queue. Fill the queue first (no WaitIdle per submit), then run it by
		// (a) the thread started afterwards, (b) ProcessQueued, (c) a one-at-a-time synchronous schedule: identical histories.
		static uint64_t QueuedHistory(int mode)
		{
			CameraLinkTest::Rig rig(2);
			CameraLink::CameraRecordPool pool(rig.Ring());
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::TimingFacts tf;
			tf.measuredSourceHz = 24.0;
			producer.SetTimingFacts(tf);
			producer.NoteTiming();
			CameraLink::CameraFitWorker worker(producer, rig.Env(&pool, &counters, 8));
			for (uint64_t i = 1; i <= 4; ++i)
				rig.PublishInputs(i);
			for (uint64_t i = 1; i <= 4; ++i)
			{
				CameraLink::CameraFitJob job = CameraLinkTest::PanJob(i, 6.0 + i, 0.0);
				if (i == 3)
					producer.NoteReset();   // between job 2 and job 3
				Assert::IsTrue(worker.Submit(job));
				if (mode == 2)
				{
					worker.ProcessQueued();   // one at a time: the reference schedule
				}
			}
			if (mode == 0)
			{
				Assert::IsTrue(worker.Start());   // the thread starts AFTER everything is queued
				worker.WaitIdle();
				worker.Stop();
			}
			else if (mode == 1)
				Assert::AreEqual(size_t(4), worker.ProcessQueued());
			Assert::AreEqual(uint64_t(1), counters.resets.load(), L"exactly one reset, applied before job 3");
			return producer.HistoryHash();
		}

		TEST_METHOD(AResetBetweenQueuedJobsAppliesBeforeThatJobWhateverTheWorkerSchedule)
		{
			const uint64_t thread = QueuedHistory(0);
			const uint64_t queued = QueuedHistory(1);
			const uint64_t oneByOne = QueuedHistory(2);
			Assert::AreEqual(oneByOne, queued);
			Assert::AreEqual(oneByOne, thread);
			// ... and the reset really mattered: without it the history differs.
			CameraLinkTest::Rig rig(2);
			CameraLink::CameraRecordPool pool(rig.Ring());
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::TimingFacts tf;
			tf.measuredSourceHz = 24.0;
			producer.SetTimingFacts(tf);
			producer.NoteTiming();
			CameraLink::CameraFitWorker worker(producer, rig.Env(&pool, &counters, 8));
			for (uint64_t i = 1; i <= 4; ++i)
			{
				rig.PublishInputs(i);
				worker.Submit(CameraLinkTest::PanJob(i, 6.0 + i, 0.0));
			}
			worker.ProcessQueued();
			Assert::IsTrue(producer.HistoryHash() != oneByOne);
		}

		// ---- the lane lease: a rebuild of the analysis lane while the camera worker holds its objects ----
		// (SK-W fix: the worker used to hold a raw SlotTable*; AnalysisLane::Configure swaps the whole LaneState at every rebuild.)
		struct LaneRig
		{
			VpIndicator::Indicator ind;
			std::atomic<uint64_t> clock{ 0 };
			VpSkeleton::AnalysisLane lane;
			VpSkeleton::Registry reg;
			std::vector<VpSkeleton::ConsumerDecl> consumers;
			VpSkeleton::GraphSettings gs;
			VpSkeleton::CardProfile card;
			VpSkeleton::TierInput tier;
			VpSkeleton::LaneSettings ls;

			LaneRig()
				: ind(1, 256)
				, lane(&ind, [this]() { return clock.fetch_add(3) + 3; })
				, reg(VpSkeleton::SkeletonProducts())
				, consumers(CameraLinkTest::Consumers({ CameraLink::CameraConsumer::Diagnostics }))
				, gs(CameraLinkTest::Settings(2, CameraLinkTest::SynthDims()))   // Addendum 2: sized for the Grid4K fit's blocks in P7
			{
				card.vramBudgetBytes = 1ull << 33;
				card.systemRamFreeBytes = 1ull << 33;
				card.uploadGBps = 10.0;
				card.computeScale = 1.0;
				card.ofaPresent = true;
				card.ofaMsPerPairRef = 2.0;
				tier.framePeriodMs = 40.0;
				ls.mode = VpSkeleton::LaneSettings::Mode::On;
			}
			uint32_t Configure() { return lane.Configure(ls, reg, consumers, gs, card, tier, 0, true); }
			// A rebuild: a different lane lead is a different graph (the same trigger class as an external-demand or period change).
			void Rebuild() { gs.laneLead = gs.laneLead == 2 ? uint8_t(3) : uint8_t(2); Configure(); }
			VpSkeleton::LaneLeaseSource Source() { return [this]() { return lane.Lease(VpSkeleton::kP7CameraFit); }; }
		};

		TEST_METHOD(ALaneRebuildWhileTheWorkerHoldsALeaseKeepsTheOldStateAliveAndRefusesTheStalePostVisibly)
		{
			LaneRig rig;
			rig.Configure();
			Assert::IsTrue(rig.lane.Active(), L"the lane built a state with P7");
			const uint64_t gen1 = rig.lane.Generation();
			Assert::IsTrue(gen1 >= 1);
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			std::vector<CameraLink::PublishOutcome> outcomes;
			std::weak_ptr<const void> oldState;
			std::unique_ptr<CameraLink::CameraFitWorker> worker;
			CameraLink::CameraRecordPool* poolRaw = nullptr;
			std::unique_ptr<CameraLink::CameraRecordPool> pool;
			{
				VpSkeleton::LaneLease first = rig.Source()();
				Assert::IsTrue(first.Owned() && first.Valid() && first.generation == gen1);
				Assert::IsTrue(first.bytes != nullptr, L"P7 is a CPU product: its bytes ring is in the lease");
				oldState = first.hold;
				pool.reset(new CameraLink::CameraRecordPool(first.table->Find(VpSkeleton::kP7CameraFit)->Ring()));
				poolRaw = pool.get();
				CameraLink::CameraFitEnv env;
				env.lease = first;
				env.leaseSource = rig.Source();
				env.pool = poolRaw;
				env.counters = &counters;
				env.queueCapacity = 4;
				env.onResult = [&outcomes](const CameraLink::CameraFitJob&, const CameraLink::CameraFitResult&, CameraLink::PublishOutcome o) { outcomes.push_back(o); };
				worker.reset(new CameraLink::CameraFitWorker(producer, env));
			}   // the test keeps no hold of its own: only the worker's lease keeps generation 1 alive
			Assert::AreEqual(gen1, worker->LaneGeneration());
			Assert::IsTrue(worker->Submit(CameraLinkTest::PanJob(1, 6.0)), L"queued against generation 1");
			rig.Rebuild();
			const uint64_t gen2 = rig.lane.Generation();
			Assert::IsTrue(gen2 > gen1, L"the rebuild produced a new LaneState generation");
			Assert::IsFalse(oldState.expired(), L"the lane dropped the old state, the worker's lease still owns it: nothing is freed under the worker");
			// The old table is still readable through the lease (this is the access that was a use-after-free with a raw pointer).
			const VpSkeleton::LaneLease held = worker->Lease();
			Assert::IsTrue(held.table != nullptr && held.table->Find(VpSkeleton::kP7CameraFit) != nullptr);
			Assert::IsTrue(held.table->Find(VpSkeleton::kP7CameraFit)->Ring() >= 1u);
			Assert::AreEqual(gen1, held.generation);
			Assert::AreEqual(size_t(1), worker->ProcessQueued());
			Assert::AreEqual(size_t(1), outcomes.size());
			Assert::IsTrue(outcomes[0] == CameraLink::PublishOutcome::StaleLane, L"a post into the old generation is refused");
			Assert::AreEqual(uint64_t(1), counters.staleLane.load(), L"... and counted");
			Assert::AreEqual(uint64_t(0), counters.published.load());
			Assert::AreEqual(uint64_t(1), counters.rebound.load(), L"the worker rebound to the new generation");
			Assert::AreEqual(gen2, worker->LaneGeneration());
			Assert::IsTrue(CameraLink::StatusLine(counters).find("1 stale lane") != std::string::npos, L"and visible in the camera status line");
			// A post stamped with the NEW generation is not refused as stale (it may still be late: no inputs are published here).
			Assert::IsTrue(worker->Submit(CameraLinkTest::PanJob(2, 6.0)));
			worker->ProcessQueued();
			Assert::AreEqual(size_t(2), outcomes.size());
			Assert::IsTrue(outcomes[1] != CameraLink::PublishOutcome::StaleLane);
			Assert::AreEqual(uint64_t(1), counters.staleLane.load(), L"no further refusals");
		}

		// Two threads rebind (Submit on the render thread, the publish on the fit thread) and each reads the lease OUTSIDE the mutex. The order
		// "A reads the old lease, B reads and installs the new one, A installs" is injected here deterministically: A's source call runs B's
		// whole Rebind before returning the older lease. The older read must NOT put the worker back on the old graph.
		TEST_METHOD(AnOlderLeaseReadNeverReplacesANewerOneWhateverTheInterleaving)
		{
			CameraLinkTest::Rig rig(2);
			CameraLink::CameraRecordPool pool(rig.Ring());
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			VpSkeleton::LaneLease older = VpSkeleton::LaneLease::Borrow(rig.table.get(), rig.bytes.get(), rig.indicator.get());
			VpSkeleton::LaneLease newer = older;
			older.generation = 1;
			newer.generation = 2;
			CameraLink::CameraFitWorker* wp = nullptr;
			int calls = 0;
			CameraLink::CameraFitEnv env = rig.Env(&pool, &counters, 4);
			env.lease = older;
			env.leaseSource = [&]() {
				++calls;
				if (calls == 1)
				{
					wp->Rebind();   // "thread B": reads (call 2 -> the newer lease) and installs it
					return older;   // "thread A" resumes with what it read BEFORE B ran
				}
				return newer;
			};
			CameraLink::CameraFitWorker worker(producer, env);
			wp = &worker;
			Assert::AreEqual(uint64_t(1), worker.LaneGeneration());
			Assert::IsFalse(worker.Rebind(), L"A's call installed nothing: B's install (inside it) was newer");
			Assert::AreEqual(2, calls);
			Assert::AreEqual(uint64_t(2), worker.LaneGeneration(), L"A's older read was rejected: the lease did not go backwards");
			Assert::AreEqual(uint64_t(1), counters.rebound.load(), L"one install, not two");
			// An empty lease (the lane dropped its state) carries the counter: newer than the state it replaces, and a valid lease of the same
			// generation then replaces the empty one.
			VpSkeleton::LaneLease empty;
			empty.generation = 3;
			VpSkeleton::LaneLease valid3 = newer;
			valid3.generation = 3;
			VpSkeleton::LaneLease stale = older;
			int phase = 0;
			env.leaseSource = [&]() { return phase == 0 ? empty : phase == 1 ? valid3 : stale; };
			CameraLink::CameraFitWorker w2(producer, env);   // starts on env.lease (generation 1)
			Assert::IsTrue(w2.Rebind(), L"the empty lease of generation 3 is newer than generation 1");
			Assert::AreEqual(uint64_t(3), w2.LaneGeneration());
			Assert::IsFalse(w2.Lease().Valid(), L"the empty lease of generation 3 was installed (the lane is gone)");
			phase = 1;
			Assert::IsTrue(w2.Rebind(), L"a valid lease of the same generation replaces the empty one");
			Assert::IsTrue(w2.Lease().Valid());
			phase = 2;
			Assert::IsFalse(w2.Rebind(), L"an older generation is never installed");
			Assert::AreEqual(uint64_t(3), w2.LaneGeneration());
		}

		TEST_METHOD(RebuildingTheLaneRepeatedlyUnderARunningWorkerThreadIsSafe)
		{
			LaneRig rig;
			rig.Configure();
			Assert::IsTrue(rig.lane.Active());
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			VpSkeleton::LaneLease first = rig.Source()();
			CameraLink::CameraRecordPool pool(first.table->Find(VpSkeleton::kP7CameraFit)->Ring());
			CameraLink::CameraFitEnv env;
			env.lease = first;
			env.leaseSource = rig.Source();
			env.pool = &pool;
			env.counters = &counters;
			env.queueCapacity = 8;
			first = VpSkeleton::LaneLease();
			CameraLink::CameraFitWorker worker(producer, env);
			env.lease = VpSkeleton::LaneLease();
			Assert::IsTrue(worker.Start());
			int submitted = 0;
			for (int i = 1; i <= 40; ++i)
			{
				if (worker.Submit(CameraLinkTest::PanJob(static_cast<uint64_t>(i), 6.0 + i * 0.1)))
					++submitted;
				if (i % 4 == 0)
					rig.Rebuild();   // the render thread swaps the LaneState while the worker thread fits and publishes
				if (i % 8 == 0)
					worker.WaitIdle();
			}
			worker.WaitIdle();
			worker.Stop();
			Assert::IsTrue(counters.fitted.load() >= 1 && counters.fitted.load() <= uint64_t(submitted), L"pairs were fitted, none invented");
			Assert::IsTrue(counters.rebound.load() >= 1, L"the rebuilds were noticed");
			Assert::IsTrue(counters.staleLane.load() + counters.late.load() + counters.published.load() <= uint64_t(submitted));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(WaitIdleWakesWhenStoppedWithQueuedWork)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WaitIdleWakesWhenStoppedWithQueuedWork)
		{
			for (int iter = 0; iter < 20; ++iter)
			{
				struct SharedState
				{
					LaneRig rig;
					CameraLink::FitCounters counters;
					std::unique_ptr<CameraLink::CameraFitProducer> producer;
					std::unique_ptr<CameraLink::CameraRecordPool> pool;
					std::mutex gateMx;
					std::condition_variable gateCv;
					bool inJob1 = false;
					bool releaseJob1 = false;
					std::atomic<bool> waiterEntered{ false };
					// Declared last so worker destroys (and joins its thread) before gateMx/pool/producer/counters/rig.
					std::shared_ptr<CameraLink::CameraFitWorker> worker;

					void ReleaseJob1()
					{
						std::lock_guard<std::mutex> lk(gateMx);
						releaseJob1 = true;
						gateCv.notify_all();
					}
				};

				struct ThreadGuard
				{
					std::shared_ptr<SharedState> state;
					std::thread thread;
					std::future<void> done;
					bool timedOut = false;

					bool WaitAndFinish(std::chrono::milliseconds timeout)
					{
						const bool ready = done.valid() && done.wait_for(timeout) == std::future_status::ready;
						if (thread.joinable())
						{
							if (ready)
								thread.join();
							else
							{
								timedOut = true;
								thread.detach();
							}
						}
						return ready;
					}

					~ThreadGuard()
					{
						if (state)
							state->ReleaseJob1();
						if (thread.joinable())
						{
							if (!timedOut && done.valid() && done.wait_for(std::chrono::seconds(2)) == std::future_status::ready)
								thread.join();
							else
								thread.detach();
						}
					}
				};

				std::shared_ptr<SharedState> state = std::make_shared<SharedState>();
				state->rig.Configure();
				state->producer.reset(new CameraLink::CameraFitProducer(CameraModel::Config(), &state->counters));
				VpSkeleton::LaneLease first = state->rig.Source()();
				state->pool.reset(new CameraLink::CameraRecordPool(first.table->Find(VpSkeleton::kP7CameraFit)->Ring()));
				std::weak_ptr<SharedState> weakState = state;
				CameraLink::CameraFitEnv env;
				env.lease = first;
				env.leaseSource = state->rig.Source();
				env.pool = state->pool.get();
				env.counters = &state->counters;
				env.queueCapacity = 8;
				env.onResult = [weakState](const CameraLink::CameraFitJob& job, const CameraLink::CameraFitResult&, CameraLink::PublishOutcome) {
					if (job.seq == 1u)
					{
						std::shared_ptr<SharedState> s = weakState.lock();
						if (!s)
							return;
						std::unique_lock<std::mutex> lk(s->gateMx);
						s->inJob1 = true;
						s->gateCv.notify_all();
						// Keep a 2x margin above stopDeadline (5s) so scheduler stalls cannot release job 1 early.
						s->gateCv.wait_for(lk, std::chrono::seconds(10), [&]() { return s->releaseJob1; });
					}
				};
				first = VpSkeleton::LaneLease();
				state->worker = std::make_shared<CameraLink::CameraFitWorker>(*state->producer, env);
				env.lease = VpSkeleton::LaneLease();

				ThreadGuard waiterGuard;
				waiterGuard.state = state;
				ThreadGuard stopperGuard;
				stopperGuard.state = state;

				Assert::IsTrue(state->worker->Start());
				for (int i = 1; i <= 8; ++i)
					state->worker->Submit(CameraLinkTest::PanJob(static_cast<uint64_t>(i), 5.0 + i * 0.1));
				{
					std::unique_lock<std::mutex> lk(state->gateMx);
					Assert::IsTrue(state->gateCv.wait_for(lk, std::chrono::seconds(5), [&]() { return state->inJob1; }),
						L"worker must reach blocking job 1 before waiter enters WaitIdle");
				}
				std::shared_ptr<std::promise<void>> donePromise = std::make_shared<std::promise<void>>();
				waiterGuard.done = donePromise->get_future();
				std::shared_ptr<CameraLink::CameraFitWorker> workerForWaiter = state->worker;
				waiterGuard.thread = std::thread([state, workerForWaiter, donePromise]() {
					state->waiterEntered.store(true, std::memory_order_release);
					workerForWaiter->WaitIdle();
					donePromise->set_value();
				});
				while (!state->waiterEntered.load(std::memory_order_acquire))
					std::this_thread::yield();
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				Assert::IsTrue(waiterGuard.done.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout,
					L"waiter must be parked inside WaitIdle while blocking job 1 holds the worker");

				// Launch Stop() on a helper thread while job 1 is still blocked and wait until Submit()
				// refuses after Stop() sets m_stopped, proving Stop() and WaitIdle() genuinely overlap.
				std::shared_ptr<std::promise<void>> stopPromise = std::make_shared<std::promise<void>>();
				stopperGuard.done = stopPromise->get_future();
				std::shared_ptr<CameraLink::CameraFitWorker> workerForStopper = state->worker;
				stopperGuard.thread = std::thread([state, workerForStopper, stopPromise]() {
					workerForStopper->Stop();
					stopPromise->set_value();
				});
				const CameraLink::CameraFitJob probeJob = CameraLinkTest::PanJob(9u, 5.9);
				const auto stopDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				bool sawRefusedAfterStop = false;
				while (std::chrono::steady_clock::now() < stopDeadline)
				{
					if (!state->worker->Submit(probeJob) &&
						state->counters.refusedAfterStop.load(std::memory_order_acquire) >= 1u)
					{
						sawRefusedAfterStop = true;
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				state->ReleaseJob1();
				Assert::IsTrue(sawRefusedAfterStop, L"Stop must begin and cause Submit to return false while job 1 is blocked");
				const bool stopped = stopperGuard.WaitAndFinish(std::chrono::seconds(5));
				const bool woke = waiterGuard.WaitAndFinish(std::chrono::seconds(5));
				Assert::IsTrue(stopped, L"Stop must finish once blocking job 1 is released");
				Assert::IsTrue(woke, L"WaitIdle must wake and return when Stop clears pending work");
			}
		}
	};
}
