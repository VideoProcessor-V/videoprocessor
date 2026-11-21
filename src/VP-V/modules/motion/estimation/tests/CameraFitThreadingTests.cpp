// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Camera link K1-5 (F2): the reader hooks only bump atomics; the worker thread owns the Fitter. 10 000 reset requests
// from the "render thread" during fits leave a deterministic, race-free sequence; the single thread drains the queue.
#include "CameraLinkTestSupport.h"
#include <VP-V/core/AnalysisLane.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/modules/motion/estimation/global_model/CameraReaders.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>

#include <atomic>
#include <functional>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(CameraFitThreadingTests)
	{
	public:
		TEST_METHOD(TenThousandResetRequestsDuringFitsAreSafeAndResetsAreCoalesced)
		{
			CameraLinkTest::Rig rig(2);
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
				CameraLinkTest::Rig rig(2);
				CameraLink::CameraRecordPool pool(rig.Ring());
				CameraLink::FitCounters counters;
				CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
				CameraLink::CameraFitWorker worker(producer, rig.Env(&pool, &counters, 8));
				worker.Start();
				for (int i = 1; i <= 12; ++i)
				{
					rig.PublishInputs(static_cast<uint64_t>(i));
					if (i == 7)
						producer.NoteReset();
					worker.Submit(CameraLinkTest::PanJob(static_cast<uint64_t>(i), 6.0 + i * 0.1));
					worker.WaitIdle();
					rig.Retire(static_cast<uint64_t>(i) - 1);
				}
				worker.Stop();
				hashes[run] = producer.HistoryHash();
			}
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
				worker.Start();
				for (int i = 1; i <= 4; ++i)
				{
					rig.PublishInputs(static_cast<uint64_t>(i));
					worker.Submit(CameraLinkTest::PanJob(static_cast<uint64_t>(i), 5.0));
				}
			}   // the destructor stops and joins: no crash, no hang
			Assert::IsTrue(true);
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
				, gs(CameraLinkTest::Settings(2))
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

		// GEM-128 MUST-5: the window between the worker's slot Publish and its pool Commit. The seal observer accepts frame 1 as sealed with
		// a published P7 while the pool entry is not yet committed: it reads the uncommitted entry and hands the record to the store, so a
		// sealed P7 is never dropped (counted sealedOk, not sealedLate).
		TEST_METHOD(TheSealObserverBetweenPublishAndCommitNeverDropsASealedP7)
		{
			CameraLinkTest::Rig rig;
			FrameAnalysis::Store store;
			FrameAnalysis::Identity id;
			id.seq = 1;
			id.width = 64;
			id.height = 36;
			store.Begin(id, FrameAnalysis::kCamera);   // the frame the seal hands to the frame-analysis store
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.deterministic = true;
			core.OnSettings(s);
			core.AttachGraph(rig.table.get(), rig.bytes.get(), rig.indicator.get());
			CameraLink::TimingFacts tf;
			tf.measuredSourceHz = 24;
			core.SetTimingFacts(tf);
			core.Producer()->NoteTiming();
			rig.PublishInputs(1);
			CameraLink::FramePhaseFacts f;
			f.seq = 1;
			Assert::IsTrue(core.SubmitField(CameraLinkTest::PanJob(1, 8).field, f));
			Assert::AreEqual(size_t(1), core.ProcessPending());
			Assert::AreEqual(uint64_t(1), core.Counters().published.load(), L"premise: the worker published P7(1)");
			CameraLink::CameraRecordPool* pool = core.Pool();
			CameraLink::PoolEntry e;
			Assert::IsTrue(pool->Get(1, e), L"premise: committed after the publish");
			// Re-enter the window: Put starts every entry uncommitted (the worker commits only after its slot Publish succeeded).
			pool->Put(1, e.record, e.field, e.haveHonoured ? &e.honoured : nullptr, e.onTime);
			CameraLink::PoolEntry probe;
			Assert::IsFalse(pool->Get(1, probe), L"premise: the committed-only read misses the entry");
			Assert::IsTrue(pool->Get(1, probe, true) && probe.record == e.record, L"premise: the entry is there, uncommitted");
			Assert::IsTrue(rig.table->Find(VpSkeleton::kP7CameraFit)->StateOf(1) == VpSkeleton::SlotState::Published, L"premise: P7(1) Published");
			const uint64_t okBefore = core.Counters().sealedOk.load(), lateBefore = core.Counters().sealedLate.load();
			f.p7SealedPublished = true;   // the lag bridge's seal accepted the Published slot
			core.OnFrameStart(f);
			Assert::AreEqual(okBefore + 1, core.Counters().sealedOk.load(), L"the sealed P7 reached the store");
			Assert::AreEqual(lateBefore, core.Counters().sealedLate.load(), L"not dropped as late");
			FrameAnalysis::Record out;
			Assert::IsTrue(store.Read(1, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kCamera, out) == FrameAnalysis::ReadStatus::Ok, L"stored");
			Assert::IsTrue(out.camera == e.record, L"the very record the worker published");
		}

		// GEM-128: reading the uncommitted entry never serves a record whose publish was LATE. The seal takes frame 1 while the worker is
		// between its claim and its publish; the entry it had Put is erased (Drop), so even the uncommitted read (FitEntryOf's) misses it.
		TEST_METHOD(ALatePublishErasesTheEntrySoTheUncommittedReadNeverServesIt)
		{
			CameraLinkTest::Rig rig(2);
			CameraLink::CameraRecordPool pool(rig.Ring());
			CameraLink::FitCounters counters;
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::CameraFitEnv env = rig.Env(&pool, &counters, 8);
			const uint64_t seq = 1;
			// Between the claim and the publish (the P7 bytes are asked for): the seal of `seq` runs, with no live fill of the camera products.
			const std::function<uint8_t*(int)> bytesOf = env.slotBytes;
			VpSkeleton::SlotTable* table = rig.table.get();
			VpIndicator::Indicator* ind = rig.indicator.get();
			bool sealedDuringClaim = false;
			env.slotBytes = [&, bytesOf, table, ind](int slot) {
				if (!sealedDuringClaim)
				{
					sealedDuringClaim = true;
					table->Resolve(seq, ind->Seal(seq), [](const VpSkeleton::Node& n, uint64_t, int, VpAncestry::Header&, uint32_t) {
						return n.id != VpSkeleton::kP7CameraFit && n.id != VpSkeleton::kCameraFitField && n.id != VpSkeleton::kP8CameraLabels
							&& n.id != VpSkeleton::kP9CameraSmoothed; });
				}
				return bytesOf(slot);
			};
			// After the Put and before the publish (the fit field product is asked for): the entry exists, uncommitted.
			bool sawUncommitted = false;
			env.fieldLeaseSource = [&pool, &sawUncommitted, seq]() {
				CameraLink::PoolEntry x;
				sawUncommitted = pool.Get(seq, x, true) && !pool.Get(seq, x);
				return VpSkeleton::LaneLease();   // no field storage: counted (fieldNoStorage), P7 is still published or found late
			};
			CameraLink::CameraFitWorker worker(producer, env);
			rig.PublishInputs(seq);
			Assert::IsTrue(worker.Submit(CameraLinkTest::PanJob(seq, 6.0)));
			worker.ProcessQueued();
			Assert::IsTrue(sealedDuringClaim, L"premise: the seal ran while the worker held the claim");
			Assert::IsTrue(sawUncommitted, L"premise: the record was Put (uncommitted) before the publish");
			Assert::AreEqual(uint64_t(0), counters.published.load(), L"the publish was late");
			Assert::AreEqual(uint64_t(1), counters.late.load(), L"counted late");
			const VpSkeleton::SlotState st = rig.table->Find(VpSkeleton::kP7CameraFit)->StateOf(seq);
			Assert::IsFalse(st == VpSkeleton::SlotState::Published || st == VpSkeleton::SlotState::Sealed, L"P7 is neither Published nor Sealed");
			CameraLink::PoolEntry e;
			Assert::IsFalse(pool.Get(seq, e, true), L"the dropped record is gone, even for the uncommitted read");
			Assert::IsFalse(pool.Get(seq, e));
		}
	};
}
