// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Y1b: P2LaneFeed, the skeleton's P2 publish sink. A real slot table (the camera rig's graph holds P1 and P2), a real Indicator, no GPU.
// The claim order (inputs pinned BEFORE the claim, nothing claimed while one is missing), provenance AheadOfa, the K1 stamp read AFTER the
// pins (a late event between the pins and the read is honoured; one after the publish makes the seal refuse the slot and the reader goes
// live), the bounded pending ring (cap 16, oldest out, counted), the generation guard, the no-lane outcome, and one claimant at a time.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/control/skeleton/P2LaneFeed.h>
#include <VP-V/modules/motion/estimation/tests/CameraLinkTestSupport.h>

#include <memory>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using Vpv::Skeleton::P2LaneFeed;
		using Outcome = P2LaneFeed::Outcome;

		VpMotion::P2Published Pair(uint64_t to, uint64_t generation = 0)
		{
			VpMotion::P2Published p;
			p.from = to - 1;
			p.to = to;
			p.generation = generation;
			p.globalUsable = true;
			return p;
		}

		// Publishes P1 of `seq` as the lane would (the one input P2 has).
		void PublishP1(CameraLinkTest::Rig& rig, uint64_t seq)
		{
			VpSkeleton::SlotSet* s = rig.table->Find(VpSkeleton::kP1HalfLuma);
			VpSkeleton::LaneTicket t;
			Assert::IsTrue(s->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t) == VpSkeleton::ClaimResult::Claimed);
			VpAncestry::Header& hdr = s->LaneHeader(t);
			VpSkeleton::LaneInputs pins;
			rig.table->LaneAncestors(VpSkeleton::kP1HalfLuma, seq, hdr, pins);
			hdr.honoured = rig.indicator->StampOf(seq);
			Assert::IsTrue(s->Publish(t) == VpSkeleton::PublishResult::Published);
			pins.Unpin();
		}

		std::unique_ptr<P2LaneFeed> MakeFeed(CameraLinkTest::Rig& rig, P2LaneFeed::GenerationFn generation = P2LaneFeed::GenerationFn())
		{
			VpSkeleton::SlotTable* t = rig.table.get();
			VpSkeleton::CpuBuffers* b = rig.bytes.get();
			VpIndicator::Indicator* i = rig.indicator.get();
			return std::unique_ptr<P2LaneFeed>(new P2LaneFeed([t, b, i]() { return VpSkeleton::LaneLease::Borrow(t, b, i); }, std::move(generation)));
		}
	}

	TEST_CLASS(P2LaneFeedTests)
	{
	public:
		TEST_METHOD(APairWithItsInputsIsClaimedAndPublishedAheadWithTheStampOfItsFrame)
		{
			CameraLinkTest::Rig rig;
			PublishP1(rig, 1);
			std::unique_ptr<P2LaneFeed> feed = MakeFeed(rig);
			Assert::IsTrue(feed->Offer(Pair(1)) == Outcome::Published);
			VpIndicator::Stamp honoured;
			Assert::IsTrue(rig.table->Find(VpSkeleton::kP2VectorPair)->HonouredOf(1, &honoured), L"the slot holds the pair");
			Assert::IsTrue(honoured == rig.indicator->StampOf(1), L"hdr.honoured = StampOf(to), read after the pins");
			const P2LaneFeed::Counters c = feed->Read();
			Assert::AreEqual(uint64_t(1), c.offered);
			Assert::AreEqual(uint64_t(1), c.published);
			Assert::AreEqual(uint64_t(0), c.pending);
		}

		TEST_METHOD(AMissingInputParksThePairAndClaimsNothingThenTheDrainPublishesIt)
		{
			CameraLinkTest::Rig rig;
			std::unique_ptr<P2LaneFeed> feed = MakeFeed(rig);
			Assert::IsTrue(feed->Offer(Pair(1)) == Outcome::Parked, L"P1 of the frame is not there yet");
			Assert::IsFalse(rig.table->Find(VpSkeleton::kP2VectorPair)->HonouredOf(1, nullptr), L"nothing was claimed while the input was missing");
			Assert::AreEqual(size_t(1), feed->Pending());
			Assert::AreEqual(size_t(1), feed->Drain(), L"still missing: it stays parked");
			PublishP1(rig, 1);
			Assert::AreEqual(size_t(0), feed->Drain());
			Assert::IsTrue(rig.table->Find(VpSkeleton::kP2VectorPair)->HonouredOf(1, nullptr), L"the retry found the slot free: it was never abandoned");
			const P2LaneFeed::Counters c = feed->Read();
			Assert::AreEqual(uint64_t(1), c.published);
			Assert::IsTrue(c.parked >= 2);
			Assert::IsTrue(c.retried >= 2);
		}

		TEST_METHOD(ALateEventBetweenThePinsAndTheStampReadIsHonoured)
		{
			CameraLinkTest::Rig rig;
			PublishP1(rig, 1);
			std::unique_ptr<P2LaneFeed> feed = MakeFeed(rig);
			const VpIndicator::Stamp before = rig.indicator->StampOf(1);
			VpIndicator::Indicator* ind = rig.indicator.get();
			feed->SetAfterPinsHookForTesting([ind]() { ind->Advance(VpIndicator::kContinuity, VpResync::Cause::DriftDrop, 1, 1); });
			Assert::IsTrue(feed->Offer(Pair(1)) == Outcome::Published);
			const VpIndicator::Stamp now = rig.indicator->StampOf(1);
			Assert::IsFalse(now == before, L"the event re-stamped frame 1");
			VpIndicator::Stamp honoured;
			Assert::IsTrue(rig.table->Find(VpSkeleton::kP2VectorPair)->HonouredOf(1, &honoured));
			Assert::IsTrue(honoured == now, L"the stamp was read AFTER the pins: the late event is in it, so the seal accepts");
		}

		TEST_METHOD(ALateEventAfterThePublishMakesTheSealRefuseTheSlot)
		{
			CameraLinkTest::Rig rig;
			PublishP1(rig, 1);
			std::unique_ptr<P2LaneFeed> feed = MakeFeed(rig);
			Assert::IsTrue(feed->Offer(Pair(1)) == Outcome::Published);
			const VpIndicator::Stamp published = rig.indicator->StampOf(1);
			rig.indicator->Advance(VpIndicator::kContinuity, VpResync::Cause::DriftDrop, 1, 1);
			VpIndicator::Stamp honoured;
			Assert::IsTrue(rig.table->Find(VpSkeleton::kP2VectorPair)->HonouredOf(1, &honoured));
			Assert::IsTrue(honoured == published, L"the content keeps the stamp it was made under");
			Assert::IsFalse(honoured == rig.indicator->StampOf(1), L"the seal compares it with StampOf(1) now and refuses it: the reader goes live");
		}

		TEST_METHOD(ASecondOfferOfTheSameFrameIsStaleNotAReclaim)
		{
			CameraLinkTest::Rig rig;
			PublishP1(rig, 1);
			std::unique_ptr<P2LaneFeed> feed = MakeFeed(rig);
			Assert::IsTrue(feed->Offer(Pair(1)) == Outcome::Published);
			Assert::IsTrue(feed->Offer(Pair(1)) == Outcome::Stale);
			Assert::AreEqual(uint64_t(1), feed->Read().published);
			Assert::AreEqual(uint64_t(1), feed->Read().stale);
		}

		TEST_METHOD(ThePendingRingIsBoundedAndTheOldestPairIsCountedWhenPushedOut)
		{
			CameraLinkTest::Rig rig;
			std::unique_ptr<P2LaneFeed> feed = MakeFeed(rig);
			for (uint64_t to = 1; to <= P2LaneFeed::kPendingCap + 3; ++to)
				Assert::IsTrue(feed->Offer(Pair(to)) == Outcome::Parked);
			Assert::AreEqual(P2LaneFeed::kPendingCap, feed->Pending());
			Assert::AreEqual(uint64_t(3), feed->Read().overwritten);
		}

		TEST_METHOD(APairOfAnOlderGenerationIsDroppedAndCounted)
		{
			CameraLinkTest::Rig rig;
			PublishP1(rig, 1);
			uint64_t slotGeneration = 5;
			std::unique_ptr<P2LaneFeed> feed = MakeFeed(rig, [&slotGeneration]() { return slotGeneration; });
			Assert::IsTrue(feed->Offer(Pair(1, 4)) == Outcome::GenerationMoved);
			Assert::IsFalse(rig.table->Find(VpSkeleton::kP2VectorPair)->HonouredOf(1, nullptr), L"nothing published for a pair of an older generation");
			Assert::AreEqual(uint64_t(1), feed->Read().generationDropped);
			Assert::IsTrue(feed->Offer(Pair(1, 5)) == Outcome::Published);
		}

		TEST_METHOD(WithoutALaneThePairIsCountedAsNoLeaseAndNeverParked)
		{
			P2LaneFeed feed([]() { return VpSkeleton::LaneLease(); }, P2LaneFeed::GenerationFn());
			Assert::IsTrue(feed.Offer(Pair(1)) == Outcome::NoLease);
			Assert::AreEqual(uint64_t(1), feed.Read().noLease);
			Assert::AreEqual(size_t(0), feed.Pending());
		}
	};
}
