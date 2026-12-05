// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// P6-CUTLAW red (unit, CPU): BillSceneFromU7 maps U7's scene answer (SkeletonFacts.h SceneAnswer) onto Bill's
// SceneDetectorResult, so on the VP-V pathway Bill's NLS / crop / subtitle resets follow U7 cuts and Bill's detector
// law is not run. Contract (p6-cutlaw-spec.md "Blue" 1):
//   !known -> Warming, every flag false, eventId held, ++unknownFrames.
//   known  -> Active, differenceEvaluated; on cut: ++eventId, ++u7Cuts, safeBoundary, hardCutConfirmed,
//             eventFramesBack = cutLate ? 1 : 0; hardCutCandidate = cutPossible || cut;
//             nearBlackEntry = fade && haveMean && mean12 <= SceneDetector12::kNearBlackAverageMax12;
//             averageLuma = mean12 / SceneDetector12::kScale10To12 when haveMean; sourceSequence / generation passed.
// Every bar below comes from the SceneDetector12 constants (Bill's 10-bit law scaled to 12 bits), never a literal.
// On the base the header does not exist: each test fails with that reason (the #else branch), the DLL still builds.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <SceneDetector.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/SceneDetector12.h>

#include <cstdint>

#if __has_include(<VP-V/modules/input/source_analysis/events/shared/BillSceneFromU7.h>)
#define P6_CUTLAW_HAVE_BILL_SCENE_FROM_U7 1
#include <VP-V/modules/input/source_analysis/events/shared/BillSceneFromU7.h>
#endif

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace BillSceneFromU7TestsNs
{
	namespace
	{
		using SD12 = Vpv::SceneDetector12;
		using Answer = Vpv::Skeleton::SceneAnswer;

		// Derived bars (copied to locals so Assert's const-reference parameters never ODR-use a class constant).
		constexpr uint32_t kNearBlackMax12 = SD12::kNearBlackAverageMax12;
		constexpr uint32_t kScale = SD12::kScale10To12;
		constexpr uint32_t kLumaMax12 = SD12::kLumaMax;
		constexpr uint32_t kBillLumaMax10 = (1u << SD12::kBillLumaBits) - 1u;

		constexpr uint64_t kSeq = 1000;
		constexpr uint64_t kGeneration = 7;

		Answer Known(bool cut)
		{
			Answer a;
			a.known = true;
			a.cut = cut;
			a.confirmed = true;
			a.from = Answer::From::Live;
			return a;
		}

		Answer Unknown()
		{
			Answer a;
			a.known = false;
			a.why = "no analysis lane";
			return a;
		}
	}

	TEST_CLASS(BillSceneFromU7Tests)
	{
	public:
#if defined(P6_CUTLAW_HAVE_BILL_SCENE_FROM_U7)
		// U7 cut -> Bill's reset flags fire and the event id advances by exactly one; cutLate -> one frame back.
		TEST_METHOD(U7CutGivesBillABoundaryAndANewEvent)
		{
			for (const bool cutLate : { false, true })
			{
				BillSceneU7State st;
				st.eventId = 41;
				const uint64_t idBefore = st.eventId;
				const uint64_t cutsBefore = st.u7Cuts;
				Answer a = Known(true);
				a.cutLate = cutLate;
				a.cutHere = !cutLate;
				const SceneDetectorResult r = BillSceneFromU7(a, false, 0u, kSeq, kGeneration, st);
				Assert::IsTrue(r.status == SceneDetectorStatus::Active, L"known -> Active");
				Assert::IsTrue(r.differenceEvaluated, L"known -> differenceEvaluated");
				Assert::IsTrue(r.safeBoundary, L"U7 cut -> safeBoundary (Bill's NLS / crop / subtitle reset)");
				Assert::IsTrue(r.hardCutConfirmed, L"U7 cut -> hardCutConfirmed");
				Assert::IsTrue(r.hardCutCandidate, L"a cut is a candidate too");
				Assert::AreEqual(idBefore + 1, st.eventId, L"state event id +1");
				Assert::AreEqual(st.eventId, r.eventId, L"result carries the new event id");
				Assert::AreEqual(cutsBefore + 1, st.u7Cuts, L"u7Cuts counted");
				Assert::AreEqual(static_cast<int>(cutLate ? 1 : 0), static_cast<int>(r.eventFramesBack), L"cutLate -> framesBack 1");
				Assert::AreEqual(kSeq, r.sourceSequence, L"sourceSequence passed through");
				Assert::AreEqual(kGeneration, r.generation, L"generation passed through");
				Assert::AreEqual(0u, r.immediateAverageLumaDifference + r.changedSampleCount + r.sampleCount + r.histogramDistance,
					L"no detector ran: diagnostic counts 0");
			}
		}

		// NEGATIVE CONTROL: known, no cut -> no boundary, event id unchanged (also when U7 only calls it possible).
		TEST_METHOD(KnownWithoutCutGivesNoBoundary)
		{
			for (const bool possible : { false, true })
			{
				BillSceneU7State st;
				st.eventId = 41;
				const uint64_t idBefore = st.eventId;
				Answer a = Known(false);
				a.cutPossible = possible;
				const SceneDetectorResult r = BillSceneFromU7(a, false, 0u, kSeq, kGeneration, st);
				Assert::IsTrue(r.status == SceneDetectorStatus::Active, L"known -> Active");
				Assert::IsFalse(r.safeBoundary, L"no cut -> no reset");
				Assert::IsFalse(r.hardCutConfirmed, L"no cut -> not confirmed");
				Assert::AreEqual(possible, r.hardCutCandidate, L"candidate = cutPossible || cut");
				Assert::AreEqual(idBefore, st.eventId, L"event id unchanged");
				Assert::AreEqual(idBefore, r.eventId, L"result keeps the current event id");
				Assert::AreEqual(uint64_t{ 0 }, st.u7Cuts, L"no cut counted");
				Assert::AreEqual(0, static_cast<int>(r.eventFramesBack), L"no frames back without a cut");
			}
		}

		// A cut, a quiet frame, a cut: ids advance only on the cuts.
		TEST_METHOD(EventIdAdvancesOnlyOnCuts)
		{
			BillSceneU7State st;
			const uint64_t start = st.eventId;
			const bool cuts[] = { true, false, false, true, false };
			uint64_t expect = start;
			for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); ++i)
			{
				if (cuts[i])
					++expect;
				const SceneDetectorResult r = BillSceneFromU7(Known(cuts[i]), false, 0u, kSeq + i, kGeneration, st);
				Assert::AreEqual(cuts[i], r.safeBoundary, L"boundary exactly on the U7 cut frames");
				Assert::AreEqual(expect, r.eventId, L"event id follows the cut count");
			}
			Assert::AreEqual(uint64_t{ 2 }, st.u7Cuts, L"two cuts in the list above");
		}

		// Unknown -> Warming, no flag at all (even if the unknown answer carries stale cut bits), counted, id held.
		TEST_METHOD(UnknownIsWarmingWithoutBoundaryAndCounted)
		{
			BillSceneU7State st;
			st.eventId = 9;
			Answer a = Unknown();
			a.cut = true;
			a.cutPossible = true;
			a.fade = true;
			const SceneDetectorResult r = BillSceneFromU7(a, true, 0u, kSeq, kGeneration, st);
			Assert::IsTrue(r.status == SceneDetectorStatus::Warming, L"!known -> Warming");
			Assert::IsFalse(r.safeBoundary || r.hardCutConfirmed || r.hardCutCandidate || r.nearBlackEntry || r.differenceEvaluated,
				L"!known -> every flag false");
			Assert::AreEqual(uint64_t{ 9 }, r.eventId, L"!known keeps the current event id");
			Assert::AreEqual(uint64_t{ 9 }, st.eventId, L"!known does not advance the id");
			Assert::AreEqual(uint64_t{ 1 }, st.unknownFrames, L"!known counted");
			Assert::AreEqual(uint64_t{ 0 }, st.u7Cuts, L"!known is not a cut");
			BillSceneFromU7(Known(false), false, 0u, kSeq + 1, kGeneration, st);
			Assert::AreEqual(uint64_t{ 1 }, st.unknownFrames, L"NEGATIVE CONTROL: a known frame is not counted unknown");
		}

		// fade + mean at / below the derived near-black bar -> nearBlackEntry; one code above, no fade, or no mean -> not.
		TEST_METHOD(NearBlackEntryFollowsFadeAndTheDerivedBar)
		{
			static_assert(kNearBlackMax12 > 0u && kNearBlackMax12 < kLumaMax12, "the derived near-black bar is inside 12 bits");
			BillSceneU7State st;
			Answer fade = Known(false);
			fade.fade = true;
			fade.fadeKeep = 0.5f;
			Assert::IsTrue(BillSceneFromU7(fade, true, kNearBlackMax12, kSeq, kGeneration, st).nearBlackEntry, L"fade at the bar");
			Assert::IsTrue(BillSceneFromU7(fade, true, 0u, kSeq, kGeneration, st).nearBlackEntry, L"fade to black");
			Assert::IsFalse(BillSceneFromU7(fade, true, kNearBlackMax12 + 1u, kSeq, kGeneration, st).nearBlackEntry,
				L"fade one 12-bit code above the bar: not near black");
			Assert::IsFalse(BillSceneFromU7(fade, true, kLumaMax12, kSeq, kGeneration, st).nearBlackEntry, L"fade + bright mean");
			Assert::IsFalse(BillSceneFromU7(fade, false, 0u, kSeq, kGeneration, st).nearBlackEntry, L"fade without a P4 mean");
			Assert::IsFalse(BillSceneFromU7(Known(false), true, 0u, kSeq, kGeneration, st).nearBlackEntry, L"dark mean, no fade");
		}

		// averageLuma is the P4 12-bit mean in Bill's 10-bit domain: mean12 / kScale10To12, over the whole 12-bit range.
		TEST_METHOD(AverageLumaIsTheMeanInBillsTenBitDomain)
		{
			static_assert(kLumaMax12 / kScale == kBillLumaMax10, "4095 / kScale10To12 is Bill's 10-bit max");
			BillSceneU7State st;
			for (uint32_t mean12 = 0; mean12 <= kLumaMax12; mean12 += kScale - 1u)
			{
				const SceneDetectorResult r = BillSceneFromU7(Known(false), true, mean12, kSeq, kGeneration, st);
				Assert::AreEqual(static_cast<uint32_t>(mean12 / kScale), static_cast<uint32_t>(r.averageLuma), L"mean12 / kScale10To12");
			}
			const SceneDetectorResult top = BillSceneFromU7(Known(false), true, kLumaMax12, kSeq, kGeneration, st);
			Assert::AreEqual(kBillLumaMax10, static_cast<uint32_t>(top.averageLuma), L"12-bit max -> Bill's 10-bit max");
		}
#else
		TEST_METHOD(U7CutGivesBillABoundaryAndANewEvent) { Missing(); }
		TEST_METHOD(KnownWithoutCutGivesNoBoundary) { Missing(); }
		TEST_METHOD(EventIdAdvancesOnlyOnCuts) { Missing(); }
		TEST_METHOD(UnknownIsWarmingWithoutBoundaryAndCounted) { Missing(); }
		TEST_METHOD(NearBlackEntryFollowsFadeAndTheDerivedBar) { Missing(); }
		TEST_METHOD(AverageLumaIsTheMeanInBillsTenBitDomain) { Missing(); }

	private:
		static void Missing()
		{
			Assert::Fail(L"BillSceneFromU7.h is missing: Bill's scene result is not yet taken from U7 on the VP-V pathway");
		}
#endif
	};
}
