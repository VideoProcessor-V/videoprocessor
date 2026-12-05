// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// P6-CUTLAW red (unit, CPU): BillSceneFromU7 maps U7's scene answer (SkeletonFacts.h SceneAnswer) plus the frame's
// shared P4 stats onto Bill's SceneDetectorResult, so on the VP-V pathway Bill's NLS / crop / subtitle / darkness
// resets follow U7 cuts and P4 darkness entries, and Bill's detector law is not run. Contract (p6-cutlaw-spec.md
// "Blue" 1 as amended by Addendum 1):
//   !known -> Warming, every flag false, eventId held, ++unknownFrames.
//   known  -> Active; differenceEvaluated = a previous answered frame; on a U7 cut (never suppressed): ++eventId,
//             ++u7Cuts, safeBoundary, hardCutConfirmed, eventFramesBack = cutLate ? 1 : 0; hardCutCandidate = cutPossible || cut.
//   darkness entry: nearBlack = haveMean && mean12 <= SceneDetector12::kNearBlackAverageMax12 && darkFractionMet;
//             entry = nearBlack && !lastNearBlack -> safeBoundary, nearBlackEntry, no hard-cut flags, ++eventId,
//             sampleCount = pixelCount; suppressed inside Bill's event cooldown after any event (SceneDetector12.cpp).
//   averageLuma = mean12 / SceneDetector12::kScale10To12 when haveMean; sourceSequence / generation passed.
// Every bar comes from the SceneDetector12 constants and expression, never a fitted literal.
// Bill's consumer check: RetainMovingPictureAtDarknessBoundary (GradualPictureBoundaryRetention.h) is CALLED with the
// mapped result, so its boundary conditions are Bill's own, not re-typed here.
// On the base the header does not exist: each test fails with that reason (the #else branch), the DLL still builds.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <SceneDetector.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/SceneDetector12.h>
#include <vprenderer/GradualPictureBoundaryRetention.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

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
		constexpr uint32_t kPixelCount = 1920u * 1080u;

		// Example measured source rates (film at NTSC timing, 60p, 240p to reach the cap); durations in 100 ns.
		const double kRates[] = { 24000.0 / 1001.0, 60.0, 240.0 };
		uint64_t Duration100ns(double rateHz) { return static_cast<uint64_t>(std::llround(1.0e7 / rateHz)); }

		// Bill's event cooldown, the SceneDetector12.cpp expression after an event (:319-321): ceil(2 s / duration), at most 300.
		uint32_t CooldownFrames(uint64_t frameDuration100ns)
		{
			const uint64_t duration = (std::max)(uint64_t{ 1 }, frameDuration100ns);
			const uint64_t cooldown = (20000000ULL + duration - 1) / duration;
			return static_cast<uint32_t>((std::min)(cooldown, uint64_t{ 300 }));
		}

		// The frame's P4 stats as BillSceneFromU7 takes them.
		struct Stats
		{
			bool haveMean = false;
			uint32_t mean12 = 0;
			bool darkFractionMet = false;
			uint32_t pixelCount = kPixelCount;
			uint64_t frameDuration100ns = 0;
		};

		Stats Dark(uint64_t duration) { return Stats{ true, kNearBlackMax12, true, kPixelCount, duration }; }
		Stats Bright(uint64_t duration) { return Stats{ true, kLumaMax12, false, kPixelCount, duration }; }
		Stats NoMean(uint64_t duration) { return Stats{ false, 0u, false, kPixelCount, duration }; }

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
		// THE ONE CALL SITE of BillSceneFromU7 (adjust here only when blue's exact signature differs).
		static SceneDetectorResult Map(const Answer& a, const Stats& s, uint64_t seq, BillSceneU7State& st)
		{
			return BillSceneFromU7(a, s.haveMean, s.mean12, s.darkFractionMet, s.pixelCount, s.frameDuration100ns,
				seq, kGeneration, st);
		}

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
				const SceneDetectorResult r = Map(a, NoMean(Duration100ns(kRates[0])), kSeq, st);
				Assert::IsTrue(r.status == SceneDetectorStatus::Active, L"known -> Active");
				Assert::IsTrue(r.safeBoundary, L"U7 cut -> safeBoundary (Bill's NLS / crop / subtitle reset)");
				Assert::IsTrue(r.hardCutConfirmed, L"U7 cut -> hardCutConfirmed");
				Assert::IsTrue(r.hardCutCandidate, L"a cut is a candidate too");
				Assert::IsFalse(r.nearBlackEntry, L"a cut without darkness is not a darkness entry");
				Assert::AreEqual(idBefore + 1, st.eventId, L"state event id +1");
				Assert::AreEqual(st.eventId, r.eventId, L"result carries the new event id");
				Assert::AreEqual(cutsBefore + 1, st.u7Cuts, L"u7Cuts counted");
				Assert::AreEqual(static_cast<int>(cutLate ? 1 : 0), static_cast<int>(r.eventFramesBack), L"cutLate -> framesBack 1");
				Assert::AreEqual(kSeq, r.sourceSequence, L"sourceSequence passed through");
				Assert::AreEqual(kGeneration, r.generation, L"generation passed through");
				Assert::AreEqual(0u, r.immediateAverageLumaDifference + r.histogramDistance, L"no detector ran: no difference counts");
			}
		}

		// NEGATIVE CONTROL: known, no cut -> no boundary, event id unchanged (also when U7 only calls it possible).
		// differenceEvaluated only from the second answered frame on.
		TEST_METHOD(KnownWithoutCutGivesNoBoundary)
		{
			for (const bool possible : { false, true })
			{
				BillSceneU7State st;
				st.eventId = 41;
				const uint64_t idBefore = st.eventId;
				Answer a = Known(false);
				a.cutPossible = possible;
				const Stats s = Bright(Duration100ns(kRates[0]));
				const SceneDetectorResult first = Map(a, s, kSeq, st);
				const SceneDetectorResult r = Map(a, s, kSeq + 1, st);
				Assert::IsFalse(first.differenceEvaluated, L"first answered frame: nothing to compare with");
				Assert::IsTrue(r.differenceEvaluated, L"second answered frame: differenceEvaluated");
				Assert::IsTrue(r.status == SceneDetectorStatus::Active, L"known -> Active");
				Assert::IsFalse(first.safeBoundary || r.safeBoundary, L"no cut, bright -> no reset");
				Assert::IsFalse(r.hardCutConfirmed, L"no cut -> not confirmed");
				Assert::AreEqual(possible, r.hardCutCandidate, L"candidate = cutPossible || cut");
				Assert::AreEqual(idBefore, st.eventId, L"event id unchanged");
				Assert::AreEqual(idBefore, r.eventId, L"result keeps the current event id");
				Assert::AreEqual(uint64_t{ 0 }, st.u7Cuts, L"no cut counted");
				Assert::AreEqual(0, static_cast<int>(r.eventFramesBack), L"no frames back without a cut");
			}
		}

		// A cut, quiet frames, a cut: ids advance only on the cuts (no mean: no darkness events).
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
				const SceneDetectorResult r = Map(Known(cuts[i]), NoMean(Duration100ns(kRates[0])), kSeq + i, st);
				Assert::AreEqual(cuts[i], r.safeBoundary, L"boundary exactly on the U7 cut frames");
				Assert::AreEqual(expect, r.eventId, L"event id follows the cut count");
			}
			Assert::AreEqual(uint64_t{ 2 }, st.u7Cuts, L"two cuts in the list above");
		}

		// Unknown -> Warming, no flag at all (even with stale cut bits and a dark P4 frame), counted, id held.
		TEST_METHOD(UnknownIsWarmingWithoutBoundaryAndCounted)
		{
			BillSceneU7State st;
			st.eventId = 9;
			Answer a = Unknown();
			a.cut = true;
			a.cutPossible = true;
			a.fade = true;
			const SceneDetectorResult r = Map(a, Dark(Duration100ns(kRates[0])), kSeq, st);
			Assert::IsTrue(r.status == SceneDetectorStatus::Warming, L"!known -> Warming");
			Assert::IsFalse(r.safeBoundary || r.hardCutConfirmed || r.hardCutCandidate || r.nearBlackEntry || r.differenceEvaluated,
				L"!known -> every flag false");
			Assert::AreEqual(uint64_t{ 9 }, r.eventId, L"!known keeps the current event id");
			Assert::AreEqual(uint64_t{ 9 }, st.eventId, L"!known does not advance the id");
			Assert::AreEqual(uint64_t{ 1 }, st.unknownFrames, L"!known counted");
			Assert::AreEqual(uint64_t{ 0 }, st.u7Cuts, L"!known is not a cut");
			Map(Known(false), Bright(Duration100ns(kRates[0])), kSeq + 1, st);
			Assert::AreEqual(uint64_t{ 1 }, st.unknownFrames, L"NEGATIVE CONTROL: a known frame is not counted unknown");
		}

		// Addendum 1: bright -> dark (mean at the derived bar, >= 9/10 dark samples) is a darkness entry without hard-cut
		// flags and without a U7 fade; staying dark (past the cooldown) gives no second event.
		TEST_METHOD(DarknessEntryIsABoundaryWithoutHardCutFlags)
		{
			for (const double rate : kRates)
			{
				const uint64_t d = Duration100ns(rate);
				BillSceneU7State st;
				Map(Known(false), Bright(d), kSeq, st);
				const uint64_t idBefore = st.eventId;
				const SceneDetectorResult r = Map(Known(false), Dark(d), kSeq + 1, st);
				Assert::IsTrue(r.safeBoundary, L"darkness entry -> safeBoundary");
				Assert::IsTrue(r.nearBlackEntry, L"darkness entry -> nearBlackEntry (no U7 fade needed)");
				Assert::IsFalse(r.hardCutCandidate || r.hardCutConfirmed, L"darkness entry has no hard-cut flags");
				Assert::IsTrue(r.differenceEvaluated, L"a previous answered frame -> differenceEvaluated");
				Assert::AreEqual(kPixelCount, r.sampleCount, L"sampleCount = the P4 record's pixelCount");
				Assert::AreEqual(idBefore + 1, r.eventId, L"darkness entry -> eventId + 1");
				Assert::AreEqual(uint64_t{ 0 }, st.u7Cuts, L"a darkness entry is not a U7 cut");
				const uint32_t stay = CooldownFrames(d) + 2u;
				for (uint32_t i = 0; i < stay; ++i)
				{
					const SceneDetectorResult x = Map(Known(false), Dark(d), kSeq + 2 + i, st);
					Assert::IsFalse(x.safeBoundary || x.nearBlackEntry, L"staying dark: no second event");
					Assert::AreEqual(idBefore + 1, x.eventId, L"staying dark: event id held");
				}
			}
		}

		// NEGATIVE CONTROL: one 12-bit code above the derived near-black bar, or dark but under the 9/10 fraction, or
		// no P4 mean -> no event.
		TEST_METHOD(BrightOrSparseDarkGivesNoDarknessEvent)
		{
			const uint64_t d = Duration100ns(kRates[0]);
			Stats aboveBar = Dark(d);
			aboveBar.mean12 = kNearBlackMax12 + 1u;
			Stats sparse = Dark(d);
			sparse.darkFractionMet = false;
			Stats noMean = Dark(d);
			noMean.haveMean = false;
			for (const Stats& s : { aboveBar, sparse, noMean, Bright(d) })
			{
				BillSceneU7State st;
				Map(Known(false), Bright(d), kSeq, st);
				const SceneDetectorResult r = Map(Known(false), s, kSeq + 1, st);
				Assert::IsFalse(r.safeBoundary || r.nearBlackEntry, L"not near black -> no darkness event");
				Assert::AreEqual(uint64_t{ 0 }, st.eventId, L"no event id");
			}
			BillSceneU7State st;
			Map(Known(false), Bright(d), kSeq, st);
			Assert::IsTrue(Map(Known(false), Dark(d), kSeq + 1, st).nearBlackEntry, L"positive twin: at the bar with 9/10 dark");
		}

		// A darkness entry inside Bill's cooldown after any event is suppressed; the first frame past it is not.
		// The cooldown frame count comes from frameDuration and the SceneDetector12 expression (CooldownFrames).
		TEST_METHOD(DarknessEntryInsideTheCooldownIsSuppressed)
		{
			for (const double rate : kRates)
				for (const bool afterCut : { true, false })
				{
					const uint64_t d = Duration100ns(rate);
					const uint32_t cooldown = CooldownFrames(d);
					Assert::IsTrue(cooldown >= 3u, L"a cooldown long enough to test inside it");
					// Offset 2 is the earliest re-entry after a darkness event (one bright frame in between).
					for (const uint32_t offset : { 2u, cooldown - 1u, cooldown })
					{
						BillSceneU7State st;
						uint64_t seq = kSeq;
						Map(Known(false), Bright(d), seq++, st);
						if (afterCut)
							Assert::IsTrue(Map(Known(true), Bright(d), seq++, st).safeBoundary, L"the event: a U7 cut");
						else
						{
							Assert::IsTrue(Map(Known(false), Dark(d), seq++, st).nearBlackEntry, L"the event: a darkness entry");
							Map(Known(false), Bright(d), seq++, st);
						}
						const uint64_t eventSeq = kSeq + 1;
						while (seq < eventSeq + offset)
							Map(Known(false), Bright(d), seq++, st);
						const SceneDetectorResult r = Map(Known(false), Dark(d), seq, st);
						Assert::AreEqual(eventSeq + offset, seq, L"the entry frame sits at the intended offset");
						const bool expectEvent = offset >= cooldown;
						const std::wstring where = L" (" + std::to_wstring(offset) + L" frames after the event, cooldown " +
							std::to_wstring(cooldown) + L")";
						Assert::AreEqual(expectEvent, r.safeBoundary, (L"darkness entry vs cooldown" + where).c_str());
						Assert::AreEqual(expectEvent, r.nearBlackEntry, (L"nearBlackEntry vs cooldown" + where).c_str());
					}
				}
		}

		// U7 owns the cut law: a cut right after another event (inside the cooldown) still fires.
		TEST_METHOD(U7CutIsNeverSuppressed)
		{
			for (const double rate : kRates)
			{
				const uint64_t d = Duration100ns(rate);
				BillSceneU7State st;
				Map(Known(false), Bright(d), kSeq, st);
				Assert::IsTrue(Map(Known(false), Dark(d), kSeq + 1, st).nearBlackEntry, L"a darkness event starts the cooldown");
				const SceneDetectorResult afterDark = Map(Known(true), Dark(d), kSeq + 2, st);
				Assert::IsTrue(afterDark.safeBoundary && afterDark.hardCutConfirmed, L"U7 cut one frame after a darkness event");
				const SceneDetectorResult afterCut = Map(Known(true), Bright(d), kSeq + 3, st);
				Assert::IsTrue(afterCut.safeBoundary && afterCut.hardCutConfirmed, L"U7 cut one frame after a U7 cut");
				Assert::AreEqual(uint64_t{ 2 }, st.u7Cuts, L"both cuts counted");
				Assert::AreEqual(afterDark.eventId + 1, afterCut.eventId, L"each cut a new event");
			}
		}

		// Bill's darkness-boundary retention, CALLED with the mapped result (its conditions are Bill's, not re-typed):
		// a VP-V darkness entry gets past Bill's boundary-kind and boundary-identity gates; NEGATIVE CONTROLS: a U7 cut
		// and a first answered dark frame (nothing compared) are rejected as "boundary-kind", like Bill's own law.
		TEST_METHOD(BillsDarknessRetentionAcceptsAVpvDarknessEntry)
		{
			const uint64_t d = Duration100ns(kRates[0]);
			const auto reasonFor = [](const SceneDetectorResult& boundary)
			{
				AlphaSourceCrop::MovingPictureTransitionState previous;
				previous.active = true;
				previous.awaitingPublication = false;
				ActivePictureFrameIdentity identity;
				identity.transportGeneration = boundary.generation;
				identity.acceptedSequence = boundary.sourceSequence;
				AlphaSourceCrop::TransitionAdmissionInput current;
				AlphaSourceCrop::GradualPictureBoundaryRetentionDiagnostics diagnostic;
				AlphaSourceCrop::RetainMovingPictureAtDarknessBoundary(previous, boundary, identity, current, &diagnostic);
				return std::string(diagnostic.reason ? diagnostic.reason : "");
			};
			const std::string kindGate = reasonFor(SceneDetectorResult{});
			Assert::IsFalse(kindGate.empty() || kindGate == "inactive-episode", L"a default result reaches Bill's boundary-kind gate");

			BillSceneU7State st;
			Map(Known(false), Bright(d), kSeq, st);
			const SceneDetectorResult entry = Map(Known(false), Dark(d), kSeq + 1, st);
			const std::string got = reasonFor(entry);
			const std::wstring wgot(got.begin(), got.end());
			Assert::IsTrue(got != kindGate, (L"VP-V darkness entry passes Bill's boundary-kind gate; reason " + wgot).c_str());
			Assert::IsTrue(got != "boundary-identity", (L"and Bill's boundary-identity gate; reason " + wgot).c_str());
			Assert::IsTrue(got != "inactive-episode", L"the episode fixture is active");

			BillSceneU7State cutState;
			Map(Known(false), Bright(d), kSeq, cutState);
			Assert::AreEqual(kindGate, reasonFor(Map(Known(true), Bright(d), kSeq + 1, cutState)), L"a U7 cut is not a darkness boundary");
			BillSceneU7State firstState;
			Assert::AreEqual(kindGate, reasonFor(Map(Known(false), Dark(d), kSeq, firstState)), L"first frame: not difference-evaluated");
		}

		// averageLuma is the P4 12-bit mean in Bill's 10-bit domain: mean12 / kScale10To12, over the whole 12-bit range.
		TEST_METHOD(AverageLumaIsTheMeanInBillsTenBitDomain)
		{
			static_assert(kLumaMax12 / kScale == kBillLumaMax10, "4095 / kScale10To12 is Bill's 10-bit max");
			const uint64_t d = Duration100ns(kRates[0]);
			BillSceneU7State st;
			for (uint32_t mean12 = 0; mean12 <= kLumaMax12; mean12 += kScale - 1u)
			{
				const Stats s{ true, mean12, false, kPixelCount, d };
				const SceneDetectorResult r = Map(Known(false), s, kSeq, st);
				Assert::AreEqual(static_cast<uint32_t>(mean12 / kScale), static_cast<uint32_t>(r.averageLuma), L"mean12 / kScale10To12");
			}
			const SceneDetectorResult top = Map(Known(false), Bright(d), kSeq, st);
			Assert::AreEqual(kBillLumaMax10, static_cast<uint32_t>(top.averageLuma), L"12-bit max -> Bill's 10-bit max");
		}
#else
		TEST_METHOD(U7CutGivesBillABoundaryAndANewEvent) { Missing(); }
		TEST_METHOD(KnownWithoutCutGivesNoBoundary) { Missing(); }
		TEST_METHOD(EventIdAdvancesOnlyOnCuts) { Missing(); }
		TEST_METHOD(UnknownIsWarmingWithoutBoundaryAndCounted) { Missing(); }
		TEST_METHOD(DarknessEntryIsABoundaryWithoutHardCutFlags) { Missing(); }
		TEST_METHOD(BrightOrSparseDarkGivesNoDarknessEvent) { Missing(); }
		TEST_METHOD(DarknessEntryInsideTheCooldownIsSuppressed) { Missing(); }
		TEST_METHOD(U7CutIsNeverSuppressed) { Missing(); }
		TEST_METHOD(BillsDarknessRetentionAcceptsAVpvDarknessEntry) { Missing(); }
		TEST_METHOD(AverageLumaIsTheMeanInBillsTenBitDomain) { Missing(); }

	private:
		static void Missing()
		{
			Assert::Fail(L"BillSceneFromU7.h is missing: Bill's scene result is not yet taken from U7 + P4 on the VP-V pathway");
		}
#endif
	};
}
