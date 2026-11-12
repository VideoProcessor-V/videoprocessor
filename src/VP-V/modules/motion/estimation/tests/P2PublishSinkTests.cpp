// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Y1b: the P2 publish sink. P2Slot calls its ONE observer after the store accepted a pair (never for a refused one), outside the store's
// mutex, with from / to / generation; a cleared observer is never called again; VectorEngine::SetP2PublishSink adds the validity epoch and
// the whole-frame usability (a FACT: z < 0.9, never a gate) and the engine clears the slot's observer when it goes. CPU only.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>

#include <memory>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		MotionAhead::FlowPtr FlowWithGlobal(bool set, float z)
		{
			std::shared_ptr<MotionAhead::Flow> flow = std::make_shared<MotionAhead::Flow>();
			flow->globalSet = set;
			flow->global[0][2] = z;
			return flow;
		}
	}

	TEST_CLASS(P2PublishSinkTests)
	{
	public:
		TEST_METHOD(TheObserverIsCalledOnceAfterAnAcceptedPairWithItsIdentity)
		{
			VpMotion::P2Slot slot(16);
			std::vector<VpMotion::P2Published> seen;
			slot.SetObserver([&seen](const VpMotion::P2Published& p, const MotionAhead::FlowPtr& f) { Assert::IsTrue(f != nullptr); seen.push_back(p); });
			Assert::IsTrue(slot.Publish(10, 11, slot.Generation(), FlowWithGlobal(true, 0.1f)));
			Assert::AreEqual(size_t(1), seen.size());
			Assert::AreEqual(uint64_t(10), seen[0].from);
			Assert::AreEqual(uint64_t(11), seen[0].to);
			Assert::AreEqual(slot.Generation(), seen[0].generation);
			Assert::IsTrue(slot.Has(10, 11), L"the pair is already in the store when the observer runs");
		}

		TEST_METHOD(ARefusedPairNeverReachesTheObserver)
		{
			VpMotion::P2Slot slot(16);
			int calls = 0;
			slot.SetObserver([&calls](const VpMotion::P2Published&, const MotionAhead::FlowPtr&) { ++calls; });
			slot.SetGeneration(3);
			Assert::IsFalse(slot.Publish(10, 11, 2, FlowWithGlobal(true, 0.1f)), L"computed under an older generation");
			Assert::AreEqual(0, calls);
		}

		TEST_METHOD(AClearedObserverIsNotCalledAgain)
		{
			VpMotion::P2Slot slot(16);
			int calls = 0;
			slot.SetObserver([&calls](const VpMotion::P2Published&, const MotionAhead::FlowPtr&) { ++calls; });
			Assert::IsTrue(slot.Publish(1, 2, slot.Generation(), FlowWithGlobal(true, 0.1f)));
			slot.SetObserver(VpMotion::P2Slot::Observer());
			Assert::IsTrue(slot.Publish(2, 3, slot.Generation(), FlowWithGlobal(true, 0.1f)));
			Assert::AreEqual(1, calls);
		}

		TEST_METHOD(TheEngineSinkAddsTheEpochAndTheGlobalUsabilityAsFacts)
		{
			VpMotion::VectorEngine engine;
			std::vector<VpMotion::P2Published> seen;
			engine.SetP2PublishSink([&seen](const VpMotion::P2Published& p) { seen.push_back(p); });
			const uint64_t gen = engine.p2Slot->Generation();
			Assert::IsTrue(engine.p2Slot->Publish(10, 11, gen, FlowWithGlobal(true, 0.2f)));
			Assert::IsTrue(engine.p2Slot->Publish(11, 12, gen, FlowWithGlobal(true, 0.95f)));
			Assert::IsTrue(engine.p2Slot->Publish(12, 13, gen, FlowWithGlobal(false, 0.0f)));
			Assert::AreEqual(size_t(3), seen.size(), L"an unusable global is a fact, never a reason to hold the pair back");
			Assert::IsTrue(seen[0].globalUsable);
			Assert::IsFalse(seen[1].globalUsable, L"z >= 0.9");
			Assert::IsFalse(seen[2].globalUsable, L"no global set");
			Assert::AreEqual(engine.motionValidity.Epoch(), seen[0].epoch);
			Assert::AreEqual(gen, engine.P2SlotGeneration());
		}

		TEST_METHOD(AnEmptySinkClearsItAndADestroyedEngineLeavesNothingCalling)
		{
			std::shared_ptr<VpMotion::P2Slot> slot;
			int calls = 0;
			{
				VpMotion::VectorEngine engine;
				slot = engine.p2Slot;
				engine.SetP2PublishSink([&calls](const VpMotion::P2Published&) { ++calls; });
				Assert::IsTrue(slot->Publish(1, 2, slot->Generation(), FlowWithGlobal(true, 0.1f)));
				engine.SetP2PublishSink(nullptr);
				Assert::IsTrue(slot->Publish(2, 3, slot->Generation(), FlowWithGlobal(true, 0.1f)));
				engine.SetP2PublishSink([&calls](const VpMotion::P2Published&) { ++calls; });
			}
			Assert::IsTrue(slot->Publish(3, 4, slot->Generation(), FlowWithGlobal(true, 0.1f)), L"a producer holding the slot after the engine went");
			Assert::AreEqual(1, calls, L"the engine cleared the observer first: no call reached the dead engine");
		}
	};
}
