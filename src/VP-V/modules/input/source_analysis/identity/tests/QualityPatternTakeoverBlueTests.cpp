// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// R13-M1 (p3-audit\r13m1-spec.md, Red contract), the asserts on the names the blue fix ADDS: VpSkeleton::kTakeoverBudgetUs (LaneInterfaces.h,
// namespace scope next to RunChunk) and QualityPattern::ProducerCounters::takeoverForcedLate. BUILDS ONLY WITH BLUE (both names are absent
// at 720c70f5f); the behaviour itself is red-tested at baseline by QualityPatternTakeoverTests.cpp on the same rig.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include "QualityPatternTakeoverRig.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	using namespace QualityPatternTakeoverNs;

	TEST_CLASS(QualityPatternTakeoverBlueTests)
	{
	public:
		// The runner passes the named constant to the producer under takeover (and it is the budget the decorator keys on); the absent
		// frames forced late by the takeover are counted in takeoverForcedLate (also in codingEvidenceLate), and nothing else is: the
		// ordinary-budget wait forces nothing, and a takeover with every summary present forces nothing.
		TEST_METHOD(TakeoverUsesTheNamedBudgetAndCountsTheFramesItForcedLate)
		{
			Assert::AreEqual(kObservedTakeoverBudget, VpSkeleton::kTakeoverBudgetUs, L"the rig's literal is the production constant");
			{
				static const int hostTag = 0;
				TakeoverRig rig(&hostTag);
				QualityPattern::QualityPatternProducer producer(&hostTag, VpSkeleton::kQualityPattern);
				SpinCountingDecorator dec(producer, kMaxTakeoverMores);
				rig.Register(&dec);
				Assert::IsTrue(rig.Step(kLaneBudgetUs) == StepOutcome::Ran, L"the lane chunk waits (More)");
				Assert::IsTrue(rig.State() == SlotState::Writing, L"fail closed: a job to take over");
				Assert::AreEqual(uint64_t(0), producer.Counters().takeoverForcedLate.load(), L"an ordinary budget forces nothing");
				Assert::IsTrue(rig.TakeOver());
				Assert::AreEqual(VpSkeleton::kTakeoverBudgetUs, dec.lastBudget, L"TakeOverCpuInFlight passes kTakeoverBudgetUs");
				Assert::IsFalse(dec.spun);
				Assert::IsTrue(rig.State() == SlotState::Published);
				Assert::AreEqual(uint64_t(kFramesNeeded), producer.Counters().takeoverForcedLate.load(), L"S .. S + lead forced late");
				Assert::AreEqual(uint64_t(kFramesNeeded), producer.Counters().codingEvidenceLate.load(), L"and shown as coding evidence late");
			}
			{
				// Negative control: every summary present before the takeover: nothing is forced late.
				static const int hostTag = 0;
				TakeoverRig rig(&hostTag);
				QualityPattern::QualityPatternProducer producer(&hostTag, VpSkeleton::kQualityPattern);
				SpinCountingDecorator dec(producer, kMaxTakeoverMores);
				rig.Register(&dec);
				Assert::IsTrue(rig.Step(kLaneBudgetUs) == StepOutcome::Ran);
				for (uint64_t s = kFrame; s <= kFrame + kLead; ++s)
					rig.Publish(s, 2.0);
				Assert::IsTrue(rig.State() == SlotState::Writing);
				Assert::IsTrue(rig.TakeOver());
				Assert::IsTrue(rig.State() == SlotState::Published);
				Assert::AreEqual(uint64_t(0), producer.Counters().takeoverForcedLate.load(), L"present summaries are never forced late");
				Assert::AreEqual(uint64_t(0), producer.Counters().codingEvidenceLate.load());
			}
		}
	};
}
