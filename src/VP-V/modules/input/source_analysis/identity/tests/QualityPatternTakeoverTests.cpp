// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// R13-M1 (p3-audit\r13m1-spec.md, Red contract; train-2-full\R13-sw-misc.md section 3): a render-thread takeover of a P15 job whose
// P16 summaries do not exist must finish (frames pushed as missing, visibly late), never spin. At 720c70f5f the producer returns More
// for every takeover chunk (the summary can only be published by the render thread, which is the one in the takeover) and
// LaneRunner::TakeOverCpuInFlight loops forever; here the SpinCountingDecorator (QualityPatternTakeoverRig.h) turns that into a
// recorded `spun` + Failed, so the test FAILS (not hangs) at baseline on the `spun` assert.
//
// This file uses no name the blue fix adds: it builds at baseline. The asserts on kTakeoverBudgetUs / takeoverForcedLate are in
// QualityPatternTakeoverBlueTests.cpp (builds only with blue).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include "QualityPatternTakeoverRig.h"

#include <cstring>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace QualityPatternTakeoverNs
	{
		bool HasRole(const Record& r) { return (r.validityBits & QualityPattern::kValidRole) != 0; }

		// A stand-in producer that waits on an EXTERNAL event (the shape of the R13-M1 defect, with nothing P15-specific): More until
		// `eventArrived`, then one chunk writes a deterministic record of the frame and returns Done.
		class ExternalWaitProducer : public ILaneProducer
		{
		public:
			VpSkeleton::ProductId Product() const override { return VpSkeleton::kQualityPattern; }
			bool Begin(const LaneJobContext& job) override { return job.out != nullptr && job.outBytes >= sizeof(Record); }
			ChunkResult RunChunk(const LaneJobContext& job, uint32_t) override
			{
				++chunks;
				if (!eventArrived)
					return ChunkResult::More;
				Record r;
				std::memset(&r, 0, sizeof(r));
				r.unit = QualityPattern::kUnitVersion;
				r.seq = job.seq;
				std::memcpy(job.out, &r, sizeof(r));
				return ChunkResult::Done;
			}

			bool eventArrived = false;
			uint32_t chunks = 0;
		};
	}

	using namespace QualityPatternTakeoverNs;

	TEST_CLASS(QualityPatternTakeoverTests)
	{
	public:
		// RED at 720c70f5f (spun == true). No summary exists for S .. S + lead and the host's registry is empty (IsLate is false: no
		// newer summary): the takeover must still finish, publish the slot, and write S as missing evidence, every absent frame counted
		// "coding evidence late".
		TEST_METHOD(TakeoverWithNoSummaryFinishesAndPublishesTheFrameAsMissing)
		{
			static const int hostTag = 0;
			TakeoverRig rig(&hostTag);
			QualityPattern::QualityPatternProducer producer(&hostTag, VpSkeleton::kQualityPattern);
			SpinCountingDecorator dec(producer, kMaxTakeoverMores);
			rig.Register(&dec);
			Assert::IsTrue(rig.runner.HasProducer(VpSkeleton::kQualityPattern), L"fixture: the decorated P15 producer is registered");
			Assert::AreEqual(uint64_t(0), rig.runner.IgnoredProducers());

			const AbsentRun run = RunAbsentSummaryTakeover(rig, producer);

			// Fail closed: the takeover really had a job to take (the lane left S Running, its slot Writing).
			Assert::IsTrue(run.laneStep == StepOutcome::Ran, L"the lane's ordinary-budget chunk waited (More)");
			Assert::IsTrue(run.beforeTakeover == SlotState::Writing, L"S was Writing when the seal took it over");
			Assert::IsTrue(run.activeBeforeTakeover, L"the runner had S in flight");
			// The ordinary-budget path keeps its wait: one More counted, nothing forced late (spec: the non-takeover path is unchanged).
			Assert::AreEqual(uint64_t(1), run.waitedBeforeTakeover, L"the lane chunk waited for the summary");
			Assert::AreEqual(uint64_t(0), run.lateBeforeTakeover, L"an ordinary budget never forces a frame late");

			// The defect: the takeover chunk waits on a summary only the (spinning) render thread could publish.
			Assert::IsFalse(dec.spun, L"R13-M1: the takeover spun (More on an external wait under the takeover budget)");
			Assert::IsTrue(run.tookOver, L"TakeOverCpuInFlight handled S");
			Assert::IsTrue(run.afterTakeover == SlotState::Published, L"the takeover published S (the seal can accept it)");
			Assert::AreEqual(uint64_t(1), rig.LaneCounters().renderAssisted.load(), L"finished by the render thread");
			Assert::AreEqual(uint64_t(0), rig.LaneCounters().chunkFailures.load());
			Assert::IsFalse(rig.runner.HasActiveJobFor(VpSkeleton::kQualityPattern, kFrame), L"the job is over");

			// S is written as missing evidence: its own record, Unknown, without kValidRole.
			const Record rec = rig.RecordAt();
			Assert::AreEqual(QualityPattern::kUnitVersion, rec.unit, L"the record was written");
			Assert::AreEqual(kFrame, rec.seq, L"the job wrote its own frame");
			Assert::AreEqual(uint8_t(QualityPattern::FrameRole::Unknown), rec.role);
			Assert::IsFalse(HasRole(rec), L"no inferred role from missing evidence");

			// Every absent frame of the job (S .. S + lead, kFramesNeeded) is counted late and shown.
			Assert::AreEqual(uint64_t(kFramesNeeded), producer.Counters().codingEvidenceLate.load(), L"each absent frame is late once");
			Assert::AreEqual(uint64_t(kFramesNeeded), producer.Counters().evidencePushed.load(), L"each absent frame was pushed as missing");
			Assert::AreEqual(uint64_t(1), producer.Counters().jobs.load());
			const std::string want = "frame pattern: coding evidence late " + std::to_string(kFramesNeeded);
			Assert::IsTrue(producer.StatusLine().find(want) != std::string::npos, L"visible: coding evidence late N");
		}

		// Negative control of the detector: a producer that waits on an external event under the takeover budget MUST trip it (spun,
		// Failed, the job abandoned, S not published), after exactly N = kMaxTakeoverMores takeover chunks. The same producer whose event
		// has arrived must NOT trip it (the decorator does not fail a producer that finishes).
		TEST_METHOD(TheSpinDetectorTripsOnAnExternalWaitAndPassesAFinishingProducer)
		{
			{
				static const int hostTag = 0;
				TakeoverRig rig(&hostTag);
				ExternalWaitProducer stub;
				SpinCountingDecorator dec(stub, kMaxTakeoverMores);
				rig.Register(&dec);
				Assert::IsTrue(rig.Step(kLaneBudgetUs) == StepOutcome::Ran, L"the lane chunk waits");
				Assert::IsTrue(rig.State() == SlotState::Writing, L"fail closed: a job to take over");
				Assert::IsTrue(rig.TakeOver());
				Assert::IsTrue(dec.spun, L"an external wait under the takeover budget is detected");
				Assert::AreEqual(kMaxTakeoverMores, dec.takeoverChunks, L"tripped at exactly N consecutive takeover Mores");
				Assert::AreEqual(1u + kMaxTakeoverMores, stub.chunks, L"one lane chunk + N takeover chunks, then stopped (no hang)");
				Assert::IsTrue(rig.State() != SlotState::Published, L"the spun job is abandoned, never published");
				Assert::AreEqual(uint64_t(1), rig.LaneCounters().chunkFailures.load());
				Assert::AreEqual(uint64_t(0), rig.LaneCounters().renderAssisted.load());
			}
			{
				static const int hostTag = 0;
				TakeoverRig rig(&hostTag);
				ExternalWaitProducer stub;
				SpinCountingDecorator dec(stub, kMaxTakeoverMores);
				rig.Register(&dec);
				Assert::IsTrue(rig.Step(kLaneBudgetUs) == StepOutcome::Ran, L"the lane chunk waits");
				Assert::IsTrue(rig.State() == SlotState::Writing);
				stub.eventArrived = true;
				Assert::IsTrue(rig.TakeOver());
				Assert::IsFalse(dec.spun, L"a producer that finishes is not flagged");
				Assert::AreEqual(1u, dec.takeoverChunks);
				Assert::IsTrue(rig.State() == SlotState::Published);
				Assert::AreEqual(uint64_t(1), rig.LaneCounters().renderAssisted.load());
				Assert::AreEqual(kFrame, rig.RecordAt().seq);
			}
		}

		// Control 2: with every summary present (published after the lane's wait, before the seal) the takeover's record is byte-identical
		// to the lane's own record of the same frame; nothing is late on either path (contrast: kFramesNeeded late in the absent run).
		TEST_METHOD(WithEverySummaryPresentTheTakeoverRecordIsBitIdenticalToTheLaneRecord)
		{
			static const int hostA = 0, hostB = 0;
			TakeoverRig viaTakeover(&hostA);
			TakeoverRig viaLane(&hostB);
			QualityPattern::QualityPatternProducer pa(&hostA, VpSkeleton::kQualityPattern);
			QualityPattern::QualityPatternProducer pb(&hostB, VpSkeleton::kQualityPattern);
			SpinCountingDecorator da(pa, kMaxTakeoverMores);
			SpinCountingDecorator db(pb, kMaxTakeoverMores);
			viaTakeover.Register(&da);
			viaLane.Register(&db);
			Assert::IsTrue(viaTakeover.Step(kLaneBudgetUs) == StepOutcome::Ran, L"A: the lane chunk waits (no summary yet)");
			Assert::IsTrue(viaLane.Step(kLaneBudgetUs) == StepOutcome::Ran, L"B: the lane chunk waits (no summary yet)");
			// The same summaries for S .. S + lead on both hosts: a 1-in-2 saw-tooth (peak 1.0, else 2.0), distinct hashes.
			for (uint64_t s = kFrame; s <= kFrame + kLead; ++s)
			{
				viaTakeover.Publish(s, (s - kFrame) % 2 == 0 ? 1.0 : 2.0);
				viaLane.Publish(s, (s - kFrame) % 2 == 0 ? 1.0 : 2.0);
			}
			Assert::IsTrue(viaTakeover.State() == SlotState::Writing, L"A: fail closed, a job to take over");
			Assert::IsTrue(viaTakeover.TakeOver());
			Assert::IsTrue(viaLane.Step(kLaneBudgetUs, true) == StepOutcome::Published, L"B: the lane finishes and publishes");
			Assert::IsFalse(da.spun);
			Assert::IsTrue(viaTakeover.State() == SlotState::Published);
			Assert::IsTrue(viaLane.State() == SlotState::Published);
			const Record a = viaTakeover.RecordAt();
			const Record b = viaLane.RecordAt();
			Assert::AreEqual(kFrame, a.seq, L"written (not the zeroed buffer)");
			Assert::AreEqual(QualityPattern::kUnitVersion, a.unit);
			Assert::AreEqual(0, std::memcmp(&a, &b, sizeof(Record)), L"takeover and lane records are the same 64 bytes");
			Assert::AreEqual(uint64_t(0), pa.Counters().codingEvidenceLate.load(), L"A: all present, nothing late");
			Assert::AreEqual(uint64_t(0), pb.Counters().codingEvidenceLate.load(), L"B: all present, nothing late");
			Assert::AreEqual(uint64_t(kFramesNeeded), pa.Counters().evidencePushed.load());
			Assert::AreEqual(uint64_t(kFramesNeeded), pb.Counters().evidencePushed.load());
		}
	};
}
