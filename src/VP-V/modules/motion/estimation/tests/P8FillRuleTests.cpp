// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Camera link K2-2: the P8 fill rule with a fake device: lane / first live / reuse / late discard / absent -> enabled = 0.
#include "CameraLinkTestSupport.h"
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelFill.h>

#include <atomic>
#include <functional>
#include <memory>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct FakeDevice : CameraLink::ILabelDevice
		{
			int produced = 0;
			bool fail = false;
			std::function<void()> onProduce;   // test hook: runs at the start of every production (a rebuild "during" it)
			std::vector<CameraLink::LabelTarget> targets;
			bool Produce(const CameraModel::CameraMotion&, const CameraLink::FieldCopy*, CameraLink::LabelTarget t) override
			{
				if (onProduce)
					onProduce();
				if (fail)
					return false;
				++produced;
				targets.push_back(t);
				return true;
			}
			pl_tex TextureOf(CameraLink::LabelTarget t) const override
			{
				return reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x1000 + (t.live ? 0x100 : 0) + t.index));
			}
		};

		struct Setup
		{
			CameraLinkTest::Rig rig;
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core;
			FakeDevice device;
			CameraLink::CameraLabelFill fill;

			Setup() : core(store), fill(*rig.table, *core.Link(), device, rig.indicator.get())
			{
				CameraLink::CameraLinkSettings s;
				s.p7Wanted = true;
				s.deterministic = true;
				core.OnSettings(s);
				core.AttachGraph(rig.table.get(), rig.bytes.get(), rig.indicator.get());
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24;
				core.SetTimingFacts(tf);
				core.Producer()->NoteTiming();
			}

			// P7 published for seq (inputs first, then the fit).
			void PublishP7(uint64_t seq)
			{
				rig.PublishInputs(seq);
				CameraLink::FramePhaseFacts f;
				f.seq = seq;
				core.SubmitField(CameraLinkTest::PanJob(seq, 8).field, f);
				core.ProcessPending();
			}

			const std::vector<VpSkeleton::ProductFrameResult>& Seal(uint64_t seq)
			{
				const VpIndicator::Stamp st = rig.indicator->Seal(seq);
				const auto& res = rig.table->Resolve(seq, st, [this](const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& h, uint32_t) {
					return n.id == VpSkeleton::kP8CameraLabels ? fill.FillLive(s, live, h) : true; });
				return res;
			}

			static const VpSkeleton::ProductFrameResult* Of(const std::vector<VpSkeleton::ProductFrameResult>& r, VpSkeleton::ProductId id)
			{
				for (const VpSkeleton::ProductFrameResult& x : r)
					if (x.id == id)
						return &x;
				return nullptr;
			}
		};
	}

	TEST_CLASS(P8FillRuleTests)
	{
	public:
		// SK-W fix: the fill used to keep a raw SlotTable&; the lane swaps its whole state at every rebuild.
		TEST_METHOD(ARebuildDuringALaneProductionRefusesThePublishCountsItAndKeepsTheOldStateAliveUntilReleased)
		{
			Setup t;
			t.PublishP7(1);
			std::shared_ptr<int> oldState = std::make_shared<int>(1);
			const std::shared_ptr<int> newState = std::make_shared<int>(2);
			std::weak_ptr<int> weakOld = oldState;
			std::atomic<uint64_t> gen{ 1 };
			VpSkeleton::SlotTable* table = t.rig.table.get();
			VpSkeleton::CpuBuffers* bytes = t.rig.bytes.get();
			VpIndicator::Indicator* ind = t.rig.indicator.get();
			const std::shared_ptr<int> firstState = oldState;
			CameraLink::CameraLabelFill fill(
				[&gen, table, bytes, ind, firstState, newState]() {
					VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(table, bytes, ind);
					l.generation = gen.load();
					l.hold = gen.load() == 1 ? std::shared_ptr<const void>(firstState) : std::shared_ptr<const void>(newState);
					return l;
				},
				*t.core.Link(), t.device);
			oldState.reset();
			Assert::AreEqual(uint64_t(1), fill.LaneGeneration());
			Assert::IsFalse(weakOld.expired(), L"generation 1 is owned by the fill's lease (and the source's capture)");
			t.device.onProduce = [&gen]() { gen = 2; };   // the lane rebuilds while the device is producing
			VpSkeleton::IGapWork* gap = fill.GapWork();
			Assert::IsTrue(gap->HasWork());
			gap->RunChunk(1000);
			Assert::AreEqual(1, t.device.produced, L"the device ran against the held (old) table: no access to freed memory");
			Assert::AreEqual(uint64_t(1), fill.Counters().staleLane.load(), L"the publish into the old generation was refused and counted");
			Assert::AreEqual(uint64_t(0), fill.Counters().lane.load());
			Assert::AreEqual(uint64_t(0), fill.Counters().laneLate.load());
			Assert::AreEqual(uint64_t(2), fill.LaneGeneration(), L"the fill rebound to the new generation");
			Assert::AreEqual(uint64_t(1), fill.Counters().rebound.load());
			Assert::IsTrue(CameraLink::LabelFillStatusLine(fill.Counters()).find("1 stale lane") != std::string::npos, L"visible in the status line");
			Assert::IsFalse(weakOld.expired(), L"the source's own capture still holds it here; the fill's lease and the production's copy are gone");
		}

		TEST_METHOD(LaneProducesInAnIdleGapBeforeTheSealAndTheSealAcceptsIt)
		{
			Setup t;
			t.PublishP7(1);
			VpSkeleton::IGapWork* gap = t.fill.GapWork();
			Assert::IsTrue(gap->HasWork());
			Assert::IsTrue(gap->Class() == VpSkeleton::GapClass::LaneCompute);
			gap->RunChunk(1000);
			Assert::AreEqual(1, t.device.produced);
			Assert::IsFalse(t.device.targets[0].live);
			Assert::IsFalse(gap->HasWork(), L"nothing more to do for the frame");
			const auto& res = t.Seal(1);
			const auto* p8 = Setup::Of(res, VpSkeleton::kP8CameraLabels);
			Assert::IsTrue(p8 && p8->final == VpSkeleton::SealOutcome::Sealed && !p8->liveFilled, L"lane result accepted");
			CameraLink::CameraLabelsView v;
			Assert::IsTrue(t.fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, v));
			Assert::IsTrue(v.available && v.tex != nullptr);
			Assert::AreEqual(1, t.device.produced, L"no second production");
		}

		TEST_METHOD(FirstLiveFillThenEveryLaterConsumerReusesIt)
		{
			Setup t;
			t.PublishP7(1);   // no gap work ran: P8 not published at the seal
			const auto& res = t.Seal(1);
			const auto* p8 = Setup::Of(res, VpSkeleton::kP8CameraLabels);
			Assert::IsTrue(p8 && p8->liveFilled && p8->final == VpSkeleton::SealOutcome::Sealed, L"the seal's live fill is the ONE producer");
			Assert::AreEqual(1, t.device.produced);
			Assert::IsTrue(t.device.targets[0].live);
			CameraLink::CameraLabelsView a, b;
			Assert::IsTrue(t.fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, a));
			Assert::IsTrue(t.fill.LabelsFor(1, CameraLink::CameraConsumer::Debander, b));
			Assert::IsTrue(a.tex == b.tex, L"same texture for every consumer");
			Assert::AreEqual(1, t.device.produced, L"reuse, never a second producer");
			Assert::AreEqual(uint64_t(2), t.fill.Counters().served.load());
		}

		TEST_METHOD(ALaneResultAfterTheSealIsDiscardedNotMerged)
		{
			Setup t;
			t.PublishP7(1);
			VpSkeleton::SlotSet* p8 = t.rig.table->Find(VpSkeleton::kP8CameraLabels);
			VpSkeleton::LaneTicket ticket;
			Assert::IsTrue(p8->Claim(1, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket) == VpSkeleton::ClaimResult::Claimed);
			t.Seal(1);   // the seal takes the frame while the lane is still writing
			Assert::IsTrue(p8->Publish(ticket) == VpSkeleton::PublishResult::Late, L"late result discarded by the slot protocol");
			Assert::IsTrue(p8->Counters().lateDiscards.load() >= 1);
		}

		TEST_METHOD(AbsentWhenP7WasNotSealedConsumersGetEnabledZero)
		{
			Setup t;
			t.rig.PublishInputs(1);          // P7 never published: the fit is late
			const auto& res = t.Seal(1);
			const auto* p8 = Setup::Of(res, VpSkeleton::kP8CameraLabels);
			Assert::IsTrue(p8 && p8->final != VpSkeleton::SealOutcome::Sealed, L"no live fit, no live labels");
			Assert::AreEqual(0, t.device.produced);
			CameraLink::CameraLabelsView v;
			Assert::IsFalse(t.fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, v));
			Assert::IsFalse(v.available);
			Assert::IsTrue(t.fill.Counters().absent.load() >= 1);
			Assert::IsTrue(t.fill.Counters().declined.load() >= 1);
		}

		// audit7 test 4 (7580ded26): the missing-field dedup (one count per frame) follows the graph's sequences. After a rebind to a new
		// lease, a missing field at a seq <= the last counted one is counted again (the new graph's frames), and the rebind is counted.
		TEST_METHOD(ARebindResetsTheMissingFieldDedup)
		{
			Setup t(false);   // P7 is published, its fit field is not
			t.PublishP7(1);
			Assert::IsTrue(t.rig.table->Find(VpSkeleton::kP7CameraFit)->StateOf(1) == VpSkeleton::SlotState::Published, L"premise: P7 published");
			Assert::IsFalse(t.rig.table->Find(VpSkeleton::kCameraFitField)->StateOf(1) == VpSkeleton::SlotState::Published, L"premise: no field");
			std::atomic<uint64_t> gen{ 1 };
			VpSkeleton::SlotTable* table = t.rig.table.get();
			VpSkeleton::CpuBuffers* bytes = t.rig.bytes.get();
			VpSkeleton::CpuBuffers* fieldBytes = t.rig.fieldBytes.get();
			VpIndicator::Indicator* ind = t.rig.indicator.get();
			CameraLink::CameraLabelFill fill(
				[&gen, table, bytes, ind]() {
					VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(table, bytes, ind);
					l.generation = gen.load();
					return l;
				},
				*t.core.Link(), t.device);
			fill.SetFieldSource([&gen, table, fieldBytes, ind]() {
				VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(table, fieldBytes, ind);
				l.generation = gen.load();
				return l;
			});
			VpSkeleton::IGapWork* gap = fill.GapWork();
			Assert::IsFalse(gap->HasWork(), L"no work without the field");
			const uint64_t first = fill.Counters().fieldMissing.load();
			Assert::AreEqual(uint64_t(1), first, L"frame 1's missing field counted once");
			Assert::IsFalse(gap->HasWork());
			Assert::AreEqual(first, fill.Counters().fieldMissing.load(), L"premise: the dedup holds without a rebind (not per poll)");
			Assert::AreEqual(uint64_t(0), fill.Counters().rebound.load());
			gen = 2;   // the lane rebuilt: a new lease over the same frame numbers
			Assert::IsFalse(gap->HasWork());
			Assert::AreEqual(uint64_t(1), fill.Counters().rebound.load(), L"the rebind is counted");
			Assert::AreEqual(first + 1, fill.Counters().fieldMissing.load(), L"frame 1 (<= the last counted seq) is counted again after the rebind");
			Assert::IsFalse(gap->HasWork());
			Assert::AreEqual(first + 1, fill.Counters().fieldMissing.load(), L"and deduplicated again on the new lease");
			Assert::AreEqual(0, t.device.produced, L"never labels without the field");
		}

		// GEM-128 MUST-5: the window between the worker's slot Publish and its pool Commit. P7(1) is Published and its pool entry exists
		// but is not yet committed: the seal's live fill reads it (FitEntryOf reads the uncommitted entry), so P8 is NOT declined.
		TEST_METHOD(ALiveFillBetweenPublishAndCommitIsNotDeclined)
		{
			Setup t;   // the worker publishes P7 and its fit field
			t.PublishP7(1);
			CameraLink::CameraRecordPool* pool = t.core.Pool();
			Assert::IsNotNull(pool);
			CameraLink::PoolEntry e;
			Assert::IsTrue(pool->Get(1, e), L"premise: the worker committed the entry");
			// Re-enter the window: the same record put again, not committed (Put always starts uncommitted; the worker commits after Publish).
			pool->Put(1, e.record, e.field, e.haveHonoured ? &e.honoured : nullptr, e.onTime);
			CameraLink::PoolEntry probe;
			Assert::IsFalse(pool->Get(1, probe), L"premise: the committed-only read misses it");
			Assert::IsTrue(pool->Get(1, probe, true) && probe.record == e.record, L"premise: the entry is there, uncommitted");
			Assert::IsTrue(t.rig.table->Find(VpSkeleton::kP7CameraFit)->StateOf(1) == VpSkeleton::SlotState::Published, L"premise: P7 Published");
			Assert::IsTrue(t.rig.table->Find(VpSkeleton::kCameraFitField)->StateOf(1) == VpSkeleton::SlotState::Published, L"premise: field Published");
			std::shared_ptr<const CameraModel::CameraMotion> rec;
			Assert::IsTrue(t.core.FitEntryOf(1, rec) && rec == e.record, L"FitEntryOf reads the Published-but-uncommitted entry");
			const uint64_t declinedBefore = t.fill.Counters().declined.load();
			const auto& res = t.Seal(1);   // no gap work ran: the seal's live fill is the producer
			const auto* p8 = Setup::Of(res, VpSkeleton::kP8CameraLabels);
			Assert::IsTrue(p8 && p8->liveFilled && p8->final == VpSkeleton::SealOutcome::Sealed, L"the live fill produced P8");
			Assert::AreEqual(declinedBefore, t.fill.Counters().declined.load(), L"not declined");
			Assert::AreEqual(uint64_t(1), t.fill.Counters().live.load());
			Assert::AreEqual(1, t.device.produced);
		}

		TEST_METHOD(ADeviceFailureDeclinesTheLiveFillAndNeverClaimsLaneSuccess)
		{
			Setup t;
			t.PublishP7(1);
			t.device.fail = true;
			VpSkeleton::IGapWork* gap = t.fill.GapWork();
			gap->RunChunk(1000);
			Assert::AreEqual(uint64_t(0), t.fill.Counters().lane.load());
			Assert::AreEqual(uint64_t(1), t.fill.Counters().laneBlocked.load());
			const auto& res = t.Seal(1);
			const auto* p8 = Setup::Of(res, VpSkeleton::kP8CameraLabels);
			Assert::IsTrue(p8 && p8->final != VpSkeleton::SealOutcome::Sealed);
			CameraLink::CameraLabelsView v;
			Assert::IsFalse(t.fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, v));
		}
	};
}
