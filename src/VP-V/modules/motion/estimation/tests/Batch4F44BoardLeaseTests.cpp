// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/core/QueueWindow.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <memory>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4Tests
{
	namespace
	{
		MotionAhead::FlowPtr MakeLeaseFlow()
		{
			auto flow = std::make_shared<MotionAhead::Flow>();
			flow->halfW = 16;
			flow->halfH = 8;
			flow->gridW = 4;
			flow->gridH = 2;
			for (int i = 0; i < 8; ++i)
			{
				flow->forward.push_back(static_cast<int16_t>(32 + 16 * i));
				flow->forward.push_back(static_cast<int16_t>(-16));
			}
			flow->backward = flow->forward;
			for (size_t i = 0; i < flow->backward.size(); ++i)
				flow->backward[i] = static_cast<int16_t>(-flow->backward[i]);
			flow->forwardCost.assign(8, 12);
			flow->backwardCost.assign(8, 12);
			MotionAhead::FlowGlobals(*flow, true);
			MotionAhead::FlowExtras(*flow);
			return flow;
		}
	}

	TEST_CLASS(Batch4F44BoardLeaseTests)
	{
	public:
		TEST_METHOD(ClearBoardAndTeardownReleaseRealLiveLeasesAndCountDroppedEpoch)
		{
			VpSkeleton::QueueWindowBoard board;
			VpSkeleton::QueueWindow win{};
			win.current = 14;
			win.back = 3;
			win.ahead = 4;
			win.aheadCompute = 2;
			win.epoch = 1;
			board.Publish(win);

			int hostTag = 0;
			VpMotion::VectorEngine engine(&hostTag);
			engine.PublishProducer(std::make_shared<MotionAhead::Producer>());
			engine.NoteFlowSourceWidth(64);
			for (uint64_t k = 11; k <= 14; ++k)
				engine.motionValidity.NoteKept(k);
			for (uint64_t k = 12; k <= 14; ++k)
				engine.p2Slot->Publish(k - 1, k, engine.p2Slot->Generation(), MakeLeaseFlow());

			engine.SetQueueWindowBoard(&board);
			engine.SetLaneAheadRuntimeStepDown(true, "late present detected");
			Assert::IsTrue(engine.LaneAheadRuntimeSteppedDown(), L"F44: runtime step-down flag must be active");
			Assert::AreEqual(std::string("late present detected"), engine.LaneAheadStepDownReason());

			// Negative control: acquire 2 real live leases while board is bound.
			VpMotion::FlowView v;
			Assert::IsTrue(engine.FlowOf(12, v), L"Precondition: pair (11,12) leased");
			Assert::IsTrue(engine.FlowOf(13, v), L"Precondition: pair (12,13) leased");
			Assert::AreEqual(2ull, engine.Leases().live, L"Precondition: 2 real live leases held before clear");
			Assert::AreNotEqual(std::string("vector lease window not fed"), engine.LeaseWindowLine());

			// 1. Explicit SetQueueWindowBoard(nullptr) (Original pathway / Demand()==nullptr) drops all live leases and counts droppedEpoch.
			const unsigned long long droppedBeforeClear = engine.Leases().droppedEpoch;
			engine.SetQueueWindowBoard(nullptr);
			Assert::AreEqual(0ull, engine.Leases().live, L"MO-03: live leases must be 0 after SetQueueWindowBoard(nullptr)");
			Assert::AreEqual(droppedBeforeClear + 2ull, engine.Leases().droppedEpoch,
				L"MO-03: clearing board must account every dropped lease in droppedEpoch");
			Assert::AreEqual(std::string("vector lease window not fed"), engine.LeaseWindowLine());

			// 2. B4-MED-01: re-bind board, create 2 live leases again, then invoke ReleaseProducerFor (GPU release / device loss).
			engine.SetQueueWindowBoard(&board);
			Assert::IsTrue(engine.FlowOf(12, v));
			Assert::IsTrue(engine.FlowOf(13, v));
			Assert::AreEqual(2ull, engine.Leases().live, L"Precondition: 2 live leases before ReleaseProducerFor");
			const unsigned long long droppedBeforeTeardown = engine.Leases().droppedEpoch;

			(void)VpMotion::VectorEngine::ReleaseProducerFor(&hostTag);
			Assert::AreEqual(0ull, engine.Leases().live, L"B4-MED-01: ReleaseProducerFor must drop all live leases");
			Assert::AreEqual(droppedBeforeTeardown + 2ull, engine.Leases().droppedEpoch,
				L"B4-MED-01: ReleaseProducerFor must increment droppedEpoch for released leases");
			Assert::AreEqual(std::string("vector lease window not fed"), engine.LeaseWindowLine(),
				L"B4-MED-01: ReleaseProducerFor teardown must clear QueueWindowBoard");

			// 3. Clearing runtime step-down restores normal state.
			engine.SetLaneAheadRuntimeStepDown(false);
			Assert::IsFalse(engine.LaneAheadRuntimeSteppedDown());
			Assert::AreEqual(std::string(), engine.LaneAheadStepDownReason());
		}
	};
}
