// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P5b-0 (doc 59 section 2.3): the de-judder / interpolation decision as recorded rows and sequences.
// Each row is a synthetic input (strength, rates, cadence, validity, RGB, interlaced, low latency, smooth
// motion, gap repair, vector demand, idle engine, file frames shown without motion) written as neutral
// Facts and mapped to the reason, the strength, the interpolation decision, the hold / status text and
// the log lines, recorded from the verbatim copy of today's UpdateDejudderEstimate decision part
// (DejudderDecisionLegacyCopy.h). The sequences (DejudderDecisionSequences.h) pin the throttles and the
// release across frames. P5b-3 adds the same checks for the policy runner (same Facts, its own adapter).
// Pure CPU.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/motion/consumers/DejudderAhead.h>
#include <VP-V/modules/motion/consumers/DejudderHistory.h>
#include <limits>
#include <VP-V/modules/motion/consumers/DejudderPolicyRunner.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/consumers/tests/DejudderDecisionRunnerHost.h>
#include <VP-V/modules/motion/consumers/tests/DejudderDecisionSequences.h>
#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/modules/motion/estimation/VectorEngineLaneAhead.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectHostConnection.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace DejudderDecisionTableTest
{
	using DejudderDecisionLegacy::Facts;
	using DejudderDecisionLegacy::Observed;
	using DejudderDecisionLegacy::Outcome;
	typedef DejudderPolicy::Reason R;
	typedef InterpolationPolicy::Reason I;
	typedef Outcome O;

	struct Expected
	{
		R reason;
		bool extrasAllowed;
		float effectiveStrength;
		int evenCycle;
		bool interpolating;
		I interpolationReason;
		double interpolationRatio;
		bool filmLike;
		bool perVsync;
		float gapPhaseScale;
		double cadenceRatio;
		bool analysisEstimate;
		O outcome;
		bool warmPendingAfter;
		bool budgetPolled;
		bool warmed;
		bool released;
		int statusPublishes;
		bool statusCleared;
		const char* firstStatusHead;
		const char* statusHead;
		const char* logs;
		unsigned long long diagModeTick;
		unsigned long long diagModeSkipped;
		const char* decisions;
	};

	struct Row
	{
		const char* name;
		void (*setup)(Facts&);
		Expected expected;
	};

	// The recorded rows' shorthands (as in the recorder).
#define DJ24 s.activeSettings.dejudderStrength=0.5; s.sourceHz=23.976; s.measuredDisplayHz=60.0; s.haveNext=true; s.nextMatches=true;
#define IP5060 s.activeSettings.interpolation=InterpolationPolicy::Mode::Auto; s.sourceHz=50.0; s.measuredDisplayHz=60.0; s.haveNext=true; s.nextMatches=true;
#define ROW(name, body, ...) { name, [](Facts& s) { (void)s; body }, __VA_ARGS__ },
	static const Row kRows[] = {
#include "DejudderDecisionRows.inl"
	};
#undef ROW
#undef IP5060
#undef DJ24

	struct RecordedSequence
	{
		const char* name;
		const char* trace;
	};
#define DECISION_SEQUENCE(name, ...) { name, __VA_ARGS__ },
	static const RecordedSequence kSequences[] = {
#include "DejudderDecisionSequenceRows.inl"
	};
#undef DECISION_SEQUENCE

	static std::wstring Wide(const std::string& v) { return std::wstring(v.begin(), v.end()); }

	static std::vector<std::string> Lines(const char* text)
	{
		std::vector<std::string> lines;
		std::istringstream in(text);
		std::string line;
		while (std::getline(in, line))
			lines.push_back(line);
		return lines;
	}

	// One row's observation against its recorded expectation (shared with P5b-3's runner check).
	static void CheckRow(const Row& row, const Observed& s, const wchar_t* who)
	{
		const Expected& e = row.expected;
		const std::wstring n = std::wstring(who) + L" " + Wide(row.name);
		std::string logs;
		for (const std::string& l : s.logs)
			logs += l + "\n";
		Assert::IsTrue(s.reason == e.reason, (n + L": reason").c_str());
		Assert::AreEqual(e.extrasAllowed, s.extrasAllowed, (n + L": extras allowed").c_str());
		Assert::IsTrue(s.effectiveStrength == e.effectiveStrength, (n + L": effective strength").c_str());
		Assert::AreEqual(e.evenCycle, s.evenCycle, (n + L": even cycle").c_str());
		Assert::AreEqual(e.interpolating, s.interpolating, (n + L": interpolating").c_str());
		Assert::IsTrue(s.interpolation.reason == e.interpolationReason, (n + L": interpolation reason").c_str());
		Assert::IsTrue(s.interpolation.ratio == e.interpolationRatio, (n + L": interpolation ratio").c_str());
		Assert::AreEqual(e.filmLike, s.interpolation.filmLike, (n + L": film-like").c_str());
		Assert::AreEqual(e.perVsync, s.interpolation.perVsync, (n + L": per-vsync").c_str());
		Assert::IsTrue(s.gapPhaseScale == e.gapPhaseScale, (n + L": gap phase scale").c_str());
		Assert::IsTrue(s.cadenceRatio == e.cadenceRatio, (n + L": cadence ratio").c_str());
		Assert::AreEqual(e.analysisEstimate, s.analysisEstimate, (n + L": analysis estimate").c_str());
		Assert::IsTrue(s.outcome == e.outcome, (n + L": outcome").c_str());
		Assert::AreEqual(e.warmPendingAfter, s.warmPendingAfter, (n + L": warm pending").c_str());
		Assert::AreEqual(e.budgetPolled, s.budgetPolled, (n + L": budget polled").c_str());
		Assert::AreEqual(e.warmed, s.warmed, (n + L": warmed").c_str());
		Assert::AreEqual(e.released, s.released, (n + L": released").c_str());
		Assert::AreEqual(e.statusPublishes, s.statusPublishes, (n + L": status publishes").c_str());
		Assert::AreEqual(e.statusCleared, s.statusCleared, (n + L": status cleared").c_str());
		Assert::AreEqual(std::string(e.firstStatusHead), s.firstStatusHead, (n + L": first publish text").c_str());
		Assert::AreEqual(std::string(e.statusHead), s.statusHead, (n + L": hold / status text").c_str());
		Assert::AreEqual(std::string(e.logs), logs, (n + L": log lines").c_str());
		std::string decisions;
		for (const std::string& d : s.decisions)
			decisions += d + "\n";
		Assert::IsTrue(s.diagModeTick == e.diagModeTick, (n + L": decision record tick").c_str());
		Assert::IsTrue(s.diagModeSkipped == e.diagModeSkipped, (n + L": decision rows skipped").c_str());
		Assert::AreEqual(std::string(e.decisions), decisions, (n + L": decision rows").c_str());
	}

	static void CheckSequence(const RecordedSequence& rec, const std::vector<std::string>& actual, const wchar_t* who)
	{
		const std::vector<std::string> expected = Lines(rec.trace);
		const std::wstring n = std::wstring(who) + L" " + Wide(rec.name);
		Assert::AreEqual(expected.size(), actual.size(), (n + L": frame count").c_str());
		for (size_t k = 0; k < expected.size(); ++k)
			Assert::AreEqual(expected[k], actual[k], (n + L": frame " + std::to_wstring(k)).c_str());
	}

	TEST_CLASS(DejudderDecisionTableTests)
	{
	public:
		TEST_METHOD(RecordedTableCoversTheDecisionSpace)
		{
			const size_t rows = sizeof(kRows) / sizeof(kRows[0]);
			Assert::IsTrue(rows >= 80, L"at least 80 recorded rows");
			// Every reason the decision can give for the de-judder appears at least once.
			bool seen[12] = {};
			for (const Row& row : kRows)
				seen[static_cast<int>(row.expected.reason)] = true;
			for (int r = 0; r < 12; ++r)
				Assert::IsTrue(seen[r], (L"a row with de-judder reason " + std::to_wstring(r)).c_str());
			const std::vector<DejudderDecisionLegacy::Sequence> sequences = DejudderDecisionLegacy::Sequences();
			Assert::AreEqual(sequences.size(), sizeof(kSequences) / sizeof(kSequences[0]), L"one recorded trace per sequence");
			for (size_t i = 0; i < sequences.size(); ++i)
				Assert::AreEqual(sequences[i].name, std::string(kSequences[i].name), L"sequence order");
		}

		// M2 P5b-3: the MOVED decision (DejudderPolicyRunner.h, the product template) over the same Facts.
		TEST_METHOD(NewRunnerReproducesEveryRecordedRow)
		{
			for (const Row& row : kRows)
			{
				Facts f;
				row.setup(f);
				CheckRow(row, DejudderDecisionRunner::RunRow(f), L"runner");
			}
		}

		TEST_METHOD(NewRunnerReproducesEveryRecordedSequence)
		{
			const std::vector<DejudderDecisionLegacy::Sequence> sequences = DejudderDecisionLegacy::Sequences();
			for (size_t i = 0; i < sequences.size() && i < sizeof(kSequences) / sizeof(kSequences[0]); ++i)
				CheckSequence(kSequences[i], DejudderDecisionRunner::RunSequence(sequences[i].base, sequences[i].steps), L"runner");
		}
	};

	// M2 P5b-7 (doc 50 Q4): the motion-history reader action at the de-judder's apply point.
	TEST_CLASS(DejudderHistoryActionTests)
	{
	public:
		// R2 off / shadow, and on with no reader registered: exactly today's epoch decision, pending untouched.
		TEST_METHOD(OffShadowOrUnregisteredIsTheEpochPath)
		{
			for (const bool resyncOn : { false, true })
				for (const bool moved : { false, true })
					for (const bool release : { false, true })
					{
						VpMotionResync::Readers readers;   // never registered (Rearms() == 0)
						MotionValidity::Pending p;
						p.changed = moved;
						p.release = release;
						Assert::AreEqual(moved, VpMotion::TakeDejudderHistoryAction(resyncOn, moved, p, readers));
						Assert::AreEqual(release, p.release, L"pending untouched");
						Assert::IsFalse(VpMotion::HistoryReaderDrives(resyncOn, readers));
					}
		}

		// Registered but resync off: still today's path (the switch decides, not the registration).
		TEST_METHOD(RegisteredButOffIsTheEpochPath)
		{
			VpMotionResync::Readers readers;
			readers.Rearm();
			MotionValidity::Pending p;
			Assert::IsFalse(VpMotion::TakeDejudderHistoryAction(false, false, p, readers));
			Assert::IsFalse(p.release);
			Assert::IsTrue(VpMotion::HistoryReaderDrives(true, readers));
			Assert::IsFalse(VpMotion::HistoryReaderDrives(false, readers));
		}

		// On and registered with nothing pending: as the epoch path; with non-empty HistoryPending:
		// action fires once (setting release when needed) and single-consumption clears it for the next call.
		TEST_METHOD(OnRegisteredNothingPendingIsTheEpochPath)
		{
			VpMotionResync::Readers readers;
			readers.Rearm();
			for (const bool moved : { false, true })
			{
				MotionValidity::Pending p;
				p.changed = moved;
				Assert::AreEqual(moved, VpMotion::TakeDejudderHistoryAction(true, moved, p, readers));
				Assert::IsFalse(p.release);
			}
			// Non-empty HistoryPending via a real Indicator FULL event: fires once and is consumed.
			VpIndicator::Indicator ind(1, 16);
			MotionValidity::State mv;
			ind.Advance(VpIndicator::kFull, VpResync::Cause::InPlaceSourceChange, 1);
			VpIndicator::Indicator::Change ch{};
			ch.seq = 1;
			ch.changed = VpIndicator::Bit(VpIndicator::kFull);
			ch.relevant = VpIndicator::Bit(VpIndicator::kFull);
			readers.OnHistory(ind, mv, ch);
			Assert::IsTrue(readers.PeekHistory().changed, L"pending history action armed");
			MotionValidity::Pending p1;
			Assert::IsTrue(VpMotion::TakeDejudderHistoryAction(true, false, p1, readers),
				L"non-empty HistoryPending must trigger action even when epochMoved is false");
			Assert::IsTrue(p1.release, L"FULL source change must set release");
			MotionValidity::Pending p2;
			Assert::IsFalse(VpMotion::TakeDejudderHistoryAction(true, false, p2, readers),
				L"single-consumption: second call with no new event must not re-fire");
			Assert::IsFalse(p2.release);
		}

		// R21 Fix 1 (adversarial + in-test negative controls): live per-frame C (`dejudderAheadPayload`) is
		// preserved across non-release ApplyMotionInvalidate() so estimate-ahead does not spuriously fail with
		// Reason::NoAfter ("no frame after next (short queue)"), while stale prior-epoch ahead history is cleared,
		// resource-releasing invalidations MUST drop C, and invalid/stale C sequence boundaries MUST drop C.
		TEST_METHOD(LiveAheadPayloadPreservedAcrossNonReleaseInvalidateAndDroppedOnRelease)
		{
			constexpr uint64_t kA = 10;
			constexpr uint64_t kB = 11;
			constexpr uint64_t kC = 12;

			auto makeConditions = [](uint64_t source, uint64_t next, uint64_t after) {
				Dejudder::AheadSchedule::Conditions c;
				c.enabled = true;
				c.renderedWarp = true;
				c.active = true;
				c.source = source;
				c.next = next;
				c.after = after;
				c.afterGap = false;
				c.estimated = source;
				c.layoutMatches = true;
				return c;
			};

			auto makeSteps = [](int& estimateCalls, uint64_t& estA, uint64_t& estB) {
				Dejudder::AheadSchedule::Steps s;
				s.snapshot = []() { return true; };
				s.uploadAfter = []() { return true; };
				s.estimate = [&estimateCalls, &estA, &estB](uint64_t a, uint64_t b) {
					++estimateCalls;
					estA = a;
					estB = b;
					return true;
				};
				return s;
			};

			// ---- Negative Control #1 (naive wipe without preservation): prove the R21 NoAfter hazard is real ----
			{
				MotionValidity::State mv;
				uint64_t seenEpoch = mv.Epoch();
				mv.Invalidate(MotionValidity::Cause::Gap);
				const MotionValidity::Pending p = mv.Consume(seenEpoch);
				Assert::IsTrue(p.changed && !p.release && !MotionValidity::ReleasesResources(p.cause),
					L"Gap before A=10 is a non-release invalidation");

				Dejudder::AheadSchedule naiveAhead;
				int seedCalls = 0;
				uint64_t seedA = 0, seedB = 0;
				naiveAhead.NoteEpoch(MotionValidity::State::kInitialEpoch);
				Assert::IsTrue(naiveAhead.TryAhead(makeConditions(8, 9, 10), makeSteps(seedCalls, seedA, seedB)),
					L"prior-epoch ahead entry seeded");
				Assert::IsTrue(naiveAhead.Pending(), L"prior-epoch ahead entry pending before invalidate");

				// Unprotected ApplyMotionInvalidate(): resets dejudderAhead AND wipes live C (after = 0).
				naiveAhead.Reset();
				uint64_t wipedAfter = 0;
				naiveAhead.NoteEpoch(p.epoch);

				int calls = 0;
				uint64_t estA = 0, estB = 0;
				Assert::IsFalse(naiveAhead.TryAhead(makeConditions(kA, kB, wipedAfter), makeSteps(calls, estA, estB)),
					L"negative control: naive wipe without C preservation fails TryAhead");
				Assert::IsTrue(naiveAhead.LastReason() == Dejudder::AheadSchedule::Reason::NoAfter,
					L"negative control: naive wipe produces spurious Reason::NoAfter");
				Assert::AreEqual<unsigned long long>(1, naiveAhead.Count(Dejudder::AheadSchedule::Reason::NoAfter),
					L"negative control: NoAfter counted");
				Assert::AreEqual(std::string("no frame after next (short queue)"),
					std::string(Dejudder::AheadSchedule::Name(naiveAhead.LastReason())),
					L"negative control: exact R21 spurious short-queue reason");
				Assert::AreEqual(0, calls, L"negative control: estimator did not run");
			}

			// ---- Protected Path (all non-release invalidations: Gap, DriftDrop, RebaseChange, etc.) ----
			const MotionValidity::Cause nonReleaseCauses[] = {
				MotionValidity::Cause::Gap,
				MotionValidity::Cause::DriftDrop,
				MotionValidity::Cause::RebaseChange,
				MotionValidity::Cause::QueueReset,
				MotionValidity::Cause::Seek,
				MotionValidity::Cause::CadenceRepeat,
				MotionValidity::Cause::SmoothMotionMix,
				MotionValidity::Cause::MotionSourceChange,
				MotionValidity::Cause::SettingsChange,
			};
			for (const MotionValidity::Cause cause : nonReleaseCauses)
			{
				const std::wstring label = L"non-release cause " + Wide(MotionValidity::Name(cause));
				Assert::IsFalse(MotionValidity::ReleasesResources(cause), (label + L": must not release resources").c_str());

				MotionValidity::State mv;
				uint64_t seenEpoch = mv.Epoch();
				const uint64_t priorEpoch = seenEpoch;
				mv.Invalidate(cause);
				const MotionValidity::Pending p = mv.Consume(seenEpoch);
				Assert::IsTrue(p.changed && !p.release && p.epoch > priorEpoch, (label + L": epoch moved, non-release").c_str());

				Dejudder::AheadSchedule ahead;
				int seedCalls = 0;
				uint64_t seedA = 0, seedB = 0;
				ahead.NoteEpoch(priorEpoch);
				Assert::IsTrue(ahead.TryAhead(makeConditions(8, 9, 10), makeSteps(seedCalls, seedA, seedB)),
					(label + L": seed stale prior-epoch ahead entry").c_str());
				Assert::IsTrue(ahead.Pending(), (label + L": stale ahead pending before invalidate").c_str());

				// ApplyMotionInvalidate() forgets prior-epoch history first.
				ahead.Reset();
				Assert::IsFalse(ahead.Pending(), (label + L": stale prior-epoch ahead entry genuinely cleared").c_str());
				Assert::IsFalse(ahead.Consume(9, 10, priorEpoch), (label + L": stale prior-epoch pair cannot hit").c_str());

				// R21 decision: preserve live per-frame C (seq=12) strictly after B (seq=11).
				const bool preserve = VpMotion::ShouldPreserveLiveAheadAfterInvalidate(
					p.release, /*hadLiveAhead=*/true, kC, /*hasNext=*/true, kB);
				Assert::IsTrue(preserve, (label + L": live C strictly after B must be preserved").c_str());

				const uint64_t afterSeq = preserve ? kC : 0;
				ahead.NoteEpoch(p.epoch);
				int calls = 0;
				uint64_t estA = 0, estB = 0;
				Assert::IsTrue(ahead.TryAhead(makeConditions(kA, kB, afterSeq), makeSteps(calls, estA, estB)),
					(label + L": TryAhead succeeds with preserved C").c_str());
				Assert::IsTrue(ahead.LastReason() == Dejudder::AheadSchedule::Reason::Ahead,
					(label + L": reason is Ahead").c_str());
				Assert::AreEqual<unsigned long long>(0, ahead.Count(Dejudder::AheadSchedule::Reason::NoAfter),
					(label + L": zero spurious NoAfter").c_str());
				Assert::AreEqual(1, calls, (label + L": estimated once").c_str());
				Assert::IsTrue(estA == kB && estB == kC, (label + L": estimated live (B, C) pair").c_str());
				Assert::IsTrue(ahead.Consume(kB, kC, p.epoch), (label + L": live (B, C) hits in new epoch").c_str());
			}

			// Reader-driven rebase-only (no epoch move, forgetRebaseHolders = true, release = false) also preserves C.
			{
				auto ind = std::make_shared<VpIndicator::Indicator>(1, 64);
				MotionValidity::State mv;
				VpMotionResync::Readers readers;
				VpMotionResync::RegisterOn(ind, mv, readers);
				ind->SealAndObserve(9);   // latch baseline
				ind->Advance(VpIndicator::kRebaseH, VpResync::Cause::None, kA);
				ind->SealAndObserve(kA);
				MotionValidity::Pending p;
				Assert::IsTrue(VpMotion::TakeDejudderHistoryAction(/*resyncOn=*/true, /*epochMoved=*/false, p, readers),
					L"reader rebase-only triggers forget action");
				Assert::IsFalse(p.release, L"reader rebase-only is non-release");
				Assert::IsTrue(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(p.release, true, kC, true, kB),
					L"reader rebase-only preserves live C");
			}

			// ---- Negative Control #2 (Release invalidations MUST NOT preserve C) ----
			const MotionValidity::Cause releaseCauses[] = {
				MotionValidity::Cause::SourceFormatChange,
				MotionValidity::Cause::Resync,
			};
			for (const MotionValidity::Cause cause : releaseCauses)
			{
				const std::wstring label = L"release cause " + Wide(MotionValidity::Name(cause));
				Assert::IsTrue(MotionValidity::ReleasesResources(cause), (label + L": must release resources").c_str());

				MotionValidity::State mv;
				uint64_t seenEpoch = mv.Epoch();
				mv.Invalidate(cause);
				const MotionValidity::Pending p = mv.Consume(seenEpoch);
				Assert::IsTrue(p.changed && p.release, (label + L": pending.release is true").c_str());

				const bool preserve = VpMotion::ShouldPreserveLiveAheadAfterInvalidate(
					p.release, /*hadLiveAhead=*/true, kC, /*hasNext=*/true, kB);
				Assert::IsFalse(preserve, (label + L": release invalidation MUST NOT preserve C").c_str());

				Dejudder::AheadSchedule ahead;
				ahead.NoteEpoch(p.epoch);
				int calls = 0;
				uint64_t estA = 0, estB = 0;
				Assert::IsFalse(ahead.TryAhead(makeConditions(kA, kB, preserve ? kC : 0), makeSteps(calls, estA, estB)),
					(label + L": TryAhead refuses after release dropped C").c_str());
				Assert::IsTrue(ahead.LastReason() == Dejudder::AheadSchedule::Reason::NoAfter,
					(label + L": Reason::NoAfter after release dropped C").c_str());
				Assert::AreEqual(0, calls, (label + L": estimator did not run on released payload").c_str());
			}

			// Coalesced release + non-release (SourceFormatChange then Gap before Consume): release bit is sticky!
			{
				MotionValidity::State mv;
				uint64_t seenEpoch = mv.Epoch();
				mv.Invalidate(MotionValidity::Cause::SourceFormatChange);
				mv.Invalidate(MotionValidity::Cause::Gap);
				const MotionValidity::Pending p = mv.Consume(seenEpoch);
				Assert::IsTrue(p.changed && p.release && p.cause == MotionValidity::Cause::Gap,
					L"coalesced FormatChange + Gap preserves release=true even though LastCause is Gap");
				Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(p.release, true, kC, true, kB),
					L"coalesced release MUST NOT preserve C");
			}

			// Reader-driven FULL release (SourceFormatChanged / RendererReset) via TakeDejudderHistoryAction: MUST NOT preserve C.
			for (const VpResync::Cause fullCause : { VpResync::Cause::SourceFormatChanged, VpResync::Cause::RendererReset })
			{
				auto ind = std::make_shared<VpIndicator::Indicator>(2, 64);
				MotionValidity::State mv;
				VpMotionResync::Readers readers;
				VpMotionResync::RegisterOn(ind, mv, readers);
				ind->SealAndObserve(9);
				ind->Advance(VpIndicator::kFull, fullCause, kA);
				ind->SealAndObserve(kA);
				MotionValidity::Pending p;
				Assert::IsTrue(VpMotion::TakeDejudderHistoryAction(/*resyncOn=*/true, /*epochMoved=*/false, p, readers),
					L"reader FULL release triggers action");
				Assert::IsTrue(p.release, L"reader FULL release raises p.release");
				Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(p.release, true, kC, true, kB),
					L"reader-driven release MUST NOT preserve C");
			}

			// Direct released = true (e.g. ReleaseDejudder() cleared dejudder / dejudderLayout): MUST NOT preserve C.
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(/*released=*/true, true, kC, true, kB),
				L"explicit released=true MUST NOT preserve C");

			// ---- Negative Control #3 (Invalid / stale C boundaries MUST NOT preserve C even when released=false) ----
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, /*hadLiveAhead=*/false, kC, true, kB),
				L"null liveAhead payload must not preserve");
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, /*liveAheadSeq=*/0, true, kB),
				L"liveAheadSeq == 0 must not preserve");
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, kC, /*hasNext=*/false, kB),
				L"missing next payload (hasNext == false) must not preserve");
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, kC, true, /*nextSeq=*/0),
				L"nextSeq == 0 must not preserve");
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, 0, true, 0),
				L"both sequences 0 must not preserve");
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, /*liveAheadSeq=*/kB, true, kB),
				L"stale C == B must not preserve");
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, /*liveAheadSeq=*/kA, true, kB),
				L"older epoch C == A < B must not preserve");
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, /*liveAheadSeq=*/1, true, kB),
				L"older epoch C < B must not preserve");
			constexpr uint64_t kMaxSeq = (std::numeric_limits<uint64_t>::max)();
			Assert::IsFalse(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, kMaxSeq, true, kMaxSeq),
				L"max uint64 C == B must not preserve");
			Assert::IsTrue(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, kMaxSeq, true, kMaxSeq - 1),
				L"max uint64 C > B preserves without overflow");
			Assert::IsTrue(VpMotion::ShouldPreserveLiveAheadAfterInvalidate(false, true, 2, true, 1),
				L"minimal valid positive boundary (B=1, C=2) preserves");
		}

		// FIX3-D1: host-level de-judder test driving TakeDejudderHistoryAction -> LastHistoryActionReleased()
		// -> ShouldPreserveLiveAheadAfterInvalidate on real dejudderAheadPayload + Dejudder::AheadSchedule state.
		// Includes mandatory in-test negative control proving an unprotected host unconditionally clearing
		// dejudderAheadPayload on Gap loses live C.
		TEST_METHOD(HostDejudderHistoryActionReleasedPreservesOrDropsLiveAheadPayload)
		{
			constexpr uint64_t kA = 20, kB = 21, kC = 22;
			struct FakePayload { uint64_t seq = 0; };

			auto makeConditions = [](uint64_t a, uint64_t b, uint64_t c) {
				Dejudder::AheadSchedule::Conditions cond;
				cond.enabled = true;
				cond.renderedWarp = true;
				cond.active = true;
				cond.source = a;
				cond.next = b;
				cond.after = c;
				cond.afterGap = false;
				cond.estimated = a;
				cond.layoutMatches = true;
				return cond;
			};
			auto makeSteps = [](int& calls, uint64_t& estA, uint64_t& estB) {
				Dejudder::AheadSchedule::Steps steps;
				steps.snapshot = []() { return true; };
				steps.uploadAfter = []() { return true; };
				steps.estimate = [&calls, &estA, &estB](uint64_t a, uint64_t b) {
					++calls;
					estA = a;
					estB = b;
					return true;
				};
				return steps;
			};

			// Drives real production Vpv::MotionHost::ApplyMotionInvalidate + ShouldPreserveLiveAheadAfterInvalidate.
			struct HostState {
				VpResync::Shadow resync;
				std::shared_ptr<VpIndicator::Indicator> ind;
				VpMotion::VectorEngine vectorEngine;
				std::unique_ptr<::Dejudder::MotionWarp> dejudder;
				Dejudder::AheadSchedule dejudderAhead;
				Vpv::Dejudder::ExtrasState dejudderExtras;
				uint64_t dejudderEstimatedSequence = 18;
				uint64_t dejudderEstimatedEpoch = 1;
				uint64_t dejudderLiveFieldFrom = 18;
				bool motionEngineWarmPending = false;
				AdaptiveDownscale::Module adaptiveDownscale;
				VpDebander::Module debander;
				DetailPulse::Module detailPulse;
				TextureRestore::Module textureRestore;
				std::shared_ptr<FakePayload> dejudderAheadPayload;
				uint64_t dejudderAheadPayloadSequence = 0;
				bool snapshotLeaseEnded = false;
				bool dejudderReleased = false;
				bool resyncOn = true;

				explicit HostState(bool useResync) : resyncOn(useResync)
				{
					resync.Configure(resyncOn ? VpResync::Shadow::Mode::On : VpResync::Shadow::Mode::Off, 16);
					if (resyncOn)
					{
						ind = resync.GetIndicator();
						Assert::IsNotNull(ind.get(), L"Shadow::Mode::On creates Indicator");
						VpMotionResync::RegisterOn(ind, vectorEngine.motionValidity, vectorEngine.motionResyncReaders);
						ind->SealAndObserve(18);
						MotionValidity::Pending initPending;
						(void)vectorEngine.TakeInvalidation(initPending);
						(void)VpMotion::TakeDejudderHistoryAction(
							resync.Driving(), initPending.changed, initPending, vectorEngine.motionResyncReaders);
					}
					dejudderExtras.dejudderMaskSequence[0] = 18;
					dejudderExtras.dejudderMaskEpoch[0] = vectorEngine.motionValidity.Epoch();
					debander.SetHoldSequenceForTest(18);
					// Seed stale prior-epoch ahead estimate (19, 20) to verify ApplyMotionInvalidate resets it.
					dejudderAhead.NoteEpoch(vectorEngine.motionValidity.Epoch());
					int seedCalls = 0;
					uint64_t sa = 0, sb = 0;
					Dejudder::AheadSchedule::Conditions c;
					c.enabled = true;
					c.renderedWarp = true;
					c.active = true;
					c.source = 18;
					c.next = 19;
					c.after = 20;
					c.afterGap = false;
					c.estimated = 18;
					c.layoutMatches = true;
					Dejudder::AheadSchedule::Steps st;
					st.snapshot = []() { return true; };
					st.uploadAfter = []() { return true; };
					st.estimate = [&seedCalls, &sa, &sb](uint64_t a, uint64_t b) { ++seedCalls; sa = a; sb = b; return true; };
					Assert::IsTrue(dejudderAhead.TryAhead(c, st), L"seeded stale ahead entry (19, 20)");
				}

				void LoadLiveC()
				{
					dejudderAheadPayload = std::make_shared<FakePayload>(FakePayload{ kC });
					dejudderAheadPayloadSequence = kC;
				}

				// Invokes production Vpv::MotionHost::ApplyMotionInvalidate + ShouldPreserveLiveAheadAfterInvalidate.
				void RunInvalidateStep(bool unprotectedNaiveClear)
				{
					const std::shared_ptr<FakePayload> liveAhead = dejudderAheadPayload;
					const uint64_t liveSeq = dejudderAheadPayloadSequence;

					Vpv::MotionHost::MotionInvalidateHost hostArgs{
						/*originalPathway=*/false,
						resync,
						vectorEngine,
						dejudder,
						dejudderAhead,
						dejudderExtras,
						dejudderEstimatedSequence,
						dejudderEstimatedEpoch,
						dejudderLiveFieldFrom,
						motionEngineWarmPending,
						adaptiveDownscale,
						debander,
						detailPulse,
						textureRestore,
						/*endSnapshotLease=*/[this]() { snapshotLeaseEnded = true; },
						/*releaseDejudder=*/[this]() {
							dejudderReleased = true;
							dejudderAhead.Reset();
							dejudderAheadPayload.reset();
							dejudderAheadPayloadSequence = 0;
						},
						/*clearAheadPayload=*/[this]() {
							dejudderAheadPayload.reset();
							dejudderAheadPayloadSequence = 0;
						}
					};
					Vpv::MotionHost::ApplyMotionInvalidate(hostArgs);

					if (unprotectedNaiveClear)
						return;   // unprotected baseline: never checks LastHistoryActionReleased / ShouldPreserveLiveAheadAfterInvalidate

					const bool released = vectorEngine.motionResyncReaders.LastHistoryActionReleased();
					if (!dejudderAheadPayload && VpMotion::ShouldPreserveLiveAheadAfterInvalidate(
							released, liveAhead != nullptr, liveSeq, /*hasNext=*/true, kB))
					{
						dejudderAheadPayload = liveAhead;
						dejudderAheadPayloadSequence = liveSeq;
					}
				}
			};

			// ---- 1. In-Test Negative Control: unprotected baseline unconditionally clears dejudderAheadPayload on Gap ----
			{
				HostState neg(/*resync=*/true);
				neg.LoadLiveC();
				neg.ind->Advance(VpIndicator::kContinuity, VpResync::Cause::DriftDrop, kA);
				neg.ind->SealAndObserve(kA);
				neg.RunInvalidateStep(/*unprotectedNaiveClear=*/true);

				Assert::IsFalse(neg.vectorEngine.motionResyncReaders.LastHistoryActionReleased(),
					L"negative control premise: Gap is non-release");
				Assert::IsNull(neg.dejudderAheadPayload.get(),
					L"negative control: unprotected unconditional clear drops live C on Gap");
				int calls = 0;
				uint64_t ea = 0, eb = 0;
				Assert::IsFalse(neg.dejudderAhead.TryAhead(makeConditions(kA, kB, neg.dejudderAheadPayloadSequence), makeSteps(calls, ea, eb)),
					L"negative control: losing live C makes TryAhead fail with NoAfter");
				Assert::IsTrue(neg.dejudderAhead.LastReason() == Dejudder::AheadSchedule::Reason::NoAfter);
				Assert::AreEqual(0, calls);
			}

			// ---- 2. Case (a): Gap / Continuity invalidation (both resyncOn=true and resyncOn=false) ----
			//         LastHistoryActionReleased() == false, live C preserved in dejudderAheadPayload, stale dejudderAhead reset.
			for (bool resyncOn : { false, true })
			{
				HostState h(resyncOn);
				h.LoadLiveC();
				const FakePayload* const livePtr = h.dejudderAheadPayload.get();
				if (resyncOn)
				{
					h.ind->Advance(VpIndicator::kContinuity, VpResync::Cause::DriftDrop, kA);
					h.ind->SealAndObserve(kA);
				}
				else
				{
					h.vectorEngine.motionValidity.Invalidate(MotionValidity::Cause::Gap);
				}
				h.RunInvalidateStep(/*unprotectedNaiveClear=*/false);

				Assert::IsFalse(h.vectorEngine.motionResyncReaders.LastHistoryActionReleased(),
					L"Gap invalidation records LastHistoryActionReleased() == false");
				Assert::IsTrue(h.snapshotLeaseEnded, L"ApplyMotionInvalidate invokes endSnapshotLease");
				Assert::IsFalse(h.dejudderReleased, L"Gap does not invoke releaseDejudder");
				Assert::IsFalse(h.motionEngineWarmPending, L"Gap leaves motionEngineWarmPending false");
				Assert::AreEqual<uint64_t>(0, h.dejudderEstimatedSequence, L"ApplyMotionInvalidate resets estimated seq");
				Assert::AreEqual<uint64_t>(0, h.dejudderExtras.dejudderMaskSequence[0], L"ApplyMotionInvalidate clears mask seq");
				Assert::AreEqual<uint64_t>(0, h.debander.HoldSequence(), L"ApplyMotionInvalidate calls debander.ForgetHold()");
				Assert::IsTrue(h.dejudderAheadPayload.get() == livePtr && h.dejudderAheadPayloadSequence == kC,
					L"live C payload preserved intact in dejudderAheadPayload after Gap");
				Assert::IsFalse(h.dejudderAhead.Consume(19, 20, h.vectorEngine.motionValidity.Epoch()),
					L"stale prior-epoch dejudderAhead entry WAS reset");

				h.dejudderAhead.NoteEpoch(h.vectorEngine.motionValidity.Epoch());
				int calls = 0;
				uint64_t ea = 0, eb = 0;
				Assert::IsTrue(h.dejudderAhead.TryAhead(makeConditions(kA, kB, h.dejudderAheadPayloadSequence), makeSteps(calls, ea, eb)),
					L"TryAhead succeeds with preserved live C after Gap");
				Assert::AreEqual(1, calls);
				Assert::IsTrue(ea == kB && eb == kC);
			}

			// ---- 3. Case (b): FormatChange / reader FULL release -> LastHistoryActionReleased() == true, live C dropped ----
			for (bool resyncOn : { false, true })
			{
				HostState h(resyncOn);
				h.LoadLiveC();
				if (resyncOn)
				{
					h.ind->Advance(VpIndicator::kFull, VpResync::Cause::SourceFormatChanged, kA);
					h.ind->SealAndObserve(kA);
				}
				else
				{
					h.vectorEngine.motionValidity.Invalidate(MotionValidity::Cause::SourceFormatChange);
				}
				h.RunInvalidateStep(/*unprotectedNaiveClear=*/false);

				Assert::IsTrue(h.vectorEngine.motionResyncReaders.LastHistoryActionReleased(),
					L"FormatChange / reader FULL release records LastHistoryActionReleased() == true");
				Assert::IsTrue(h.dejudderReleased, L"release invalidation invokes releaseDejudder");
				Assert::IsTrue(h.motionEngineWarmPending, L"release invalidation arms motionEngineWarmPending");
				Assert::IsNull(h.dejudderAheadPayload.get(),
					L"live C payload MUST be dropped on resource-releasing invalidation");
				Assert::AreEqual<uint64_t>(0, h.dejudderAheadPayloadSequence);
				int calls = 0;
				uint64_t ea = 0, eb = 0;
				Assert::IsFalse(h.dejudderAhead.TryAhead(makeConditions(kA, kB, h.dejudderAheadPayloadSequence), makeSteps(calls, ea, eb)),
					L"TryAhead refuses after release dropped C");
				Assert::IsTrue(h.dejudderAhead.LastReason() == Dejudder::AheadSchedule::Reason::NoAfter);
				Assert::AreEqual(0, calls);

				// Next quiet frame with no invalidation resets LastHistoryActionReleased() back to false (never sticky).
				h.LoadLiveC();
				h.RunInvalidateStep(/*unprotectedNaiveClear=*/false);
				Assert::IsFalse(h.vectorEngine.motionResyncReaders.LastHistoryActionReleased(),
					L"subsequent quiet frame clears LastHistoryActionReleased() back to false");
				Assert::IsNotNull(h.dejudderAheadPayload.get());
			}
		}
	};

	TEST_CLASS(DejudderPolicyQueueDipAuditTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(UnknownRatesServesAnalysisDemandAndSingleFrameQueueDipKeepsMatcherAlive)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UnknownRatesServesAnalysisDemandAndSingleFrameQueueDipKeepsMatcherAlive)
		{
			// 1. UnknownRates (e.g. startup/capture rate not yet locked) with active analysis vector demand
			//    must set analysisEstimate = true and enter PairCheck rather than starving P3 consumers.
			Facts unknownFacts;
			unknownFacts.activeSettings.dejudderStrength = 0.5;
			unknownFacts.sourceHz = 0.0;
			unknownFacts.measuredDisplayHz = 60.0;
			unknownFacts.sourceSequence = 1;
			unknownFacts.haveNext = true;
			unknownFacts.nextMatches = true;
			unknownFacts.vectorDemand.estimate = true;
			unknownFacts.vectorDemand.mode = VectorDemand::Mode::Forward;
			unknownFacts.vectorDemand.served = 1u << static_cast<int>(VectorDemand::Consumer::TemporalDetail);
			const Observed unknownObs = DejudderDecisionRunner::RunRow(unknownFacts);
			Assert::IsTrue(unknownObs.reason == DejudderPolicy::Reason::UnknownRates);
			Assert::IsTrue(unknownObs.analysisEstimate, L"UnknownRates with vector demand must permit analysisEstimate");
			Assert::IsTrue(unknownObs.outcome == Outcome::PairCheck);
			Assert::IsFalse(unknownObs.released);

			// 2. Matched-rate 1-frame queue dip (haveNext == false, interpolationFillGaps == false) while
			//    analysis vector demand remains active must return NoEstimate without tearing down dejudder.
			Facts dipFacts;
			dipFacts.activeSettings.dejudderStrength = 0.5;
			dipFacts.sourceHz = 60.0;
			dipFacts.measuredDisplayHz = 60.0;
			dipFacts.sourceSequence = 2;
			dipFacts.dejudder = true;
			dipFacts.haveNext = false;
			dipFacts.nextMatches = false;
			dipFacts.activeSettings.interpolationFillGaps = false;
			dipFacts.vectorDemand.estimate = true;
			dipFacts.vectorDemand.mode = VectorDemand::Mode::Forward;
			dipFacts.vectorDemand.served = 1u << static_cast<int>(VectorDemand::Consumer::TemporalDetail);
			const Observed dipObs = DejudderDecisionRunner::RunRow(dipFacts);
			Assert::IsFalse(dipObs.analysisEstimate, L"cannot estimate without haveNext");
			Assert::IsTrue(dipObs.outcome == Outcome::NoEstimate, L"queue dip must not enter ReleaseBranch");
			Assert::IsFalse(dipObs.released, L"live matcher must survive a 1-frame matched-rate queue dip");

			// Negative control: when vectorDemand is off, matched-rate with no fill-gaps still releases cleanly.
			Facts idleFacts = dipFacts;
			idleFacts.vectorDemand = {};
			const Observed idleObs = DejudderDecisionRunner::RunRow(idleFacts);
			Assert::IsTrue(idleObs.outcome == Outcome::ReleaseBranch);
			Assert::IsTrue(idleObs.released);
		}
		// GAP-18 (CPU parts from b5bace9f):
		//   1. Real SpareHost -> VectorEngine (BindLaneAheadForTesting + BindLaneAheadRing(&ahead.MutableRing()))
		//      produces a MadeHere slot entry (11, 12); VpMotion::RunDejudderDecision with dejudderWarpRendered=false
		//      (!renderedWarpEligible) drives DiscardLaneAheadAtRender(DiscardCause::PictureChanged) clearing the ring,
		//      whereas dejudderWarpRendered=true (renderedWarpEligible) consumes the MadeHere slot entry cleanly.
		//   2. Real VpMotion::RunDejudderDecision (Outcome::PairCheck) + VectorEngine::motionValidity mid-estimate
		//      invalidation rejects stale dejudderEstimatedSequence / dejudderEstimatedEpoch stamping, contrasted
		//      against a clean estimate callback that stamps them.
		//   3. Verifies exact renderer-DLL host TU wiring in DejudderPolicyRunnerHost.cpp (RunDejudderPolicy) and
		//      PhaseTimeline.inl (RunVpPhaseInterpolation: finite positive dtSec + DrainReadyForFrame(vpPhaseSeqA, dtSec)).
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap18LaneAheadPictureChangedDiscardMidEstimateEpochRejectAndPhaseTimelineDt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap18LaneAheadPictureChangedDiscardMidEstimateEpochRejectAndPhaseTimelineDt)
		{
			// 1. Real SpareHost MadeHere slot entry + RunDejudderDecision (!renderedWarpEligible vs renderedWarpEligible)
			{
				// Strict lifetime order: spare, board, and ahead declared BEFORE engine so ~VectorEngine() unbinds first.
				VpSkeleton::SpareHost spare;
				VpSkeleton::QueueWindowBoard board;
				Dejudder::AheadSchedule ahead;
				ahead.SetCapacity(2);
				VpMotion::VectorEngine engine;

				engine.SetQueueWindowBoard(&board);
				engine.BindLaneAheadRing(&ahead.MutableRing());

				auto acquireFn = [](VpSkeleton::ProductId, uint64_t seq, VpSkeleton::AcquireForm) {
					VpSkeleton::AcquireResult r;
					r.status = VpSkeleton::AcquireStatus::Reused;
					r.source = VpSkeleton::AcquireSource::Memo;
					r.cpuBytes = static_cast<size_t>(seq);
					return r;
				};
				std::vector<VpMotion::LaneAhead::EntryKey> slotEstimatedPairs;
				auto estimateFn = [&slotEstimatedPairs](const VpMotion::LaneAhead::EntryKey& k, int,
					const VpSkeleton::AcquireResult&, const VpSkeleton::AcquireResult&) -> double {
					slotEstimatedPairs.push_back(k);
					return 1.0;
				};
				engine.BindLaneAheadForTesting(&spare, acquireFn, estimateFn);

				auto produceSlotPairAfter = [&](uint64_t presentedSeq) {
					const uint64_t curEpoch = engine.motionValidity.Epoch();
					ahead.NoteEpoch(curEpoch);
					VpSkeleton::QueueWindow w;
					w.current = presentedSeq;
					w.ahead = 2u;
					w.aheadCompute = 2u;
					w.epoch = curEpoch;
					board.Publish(w);

					VpMotion::LaneAhead::Input laIn;
					laIn.key = VpMotion::LaneAhead::SpareKey::On;
					laIn.matcherActive = true;
					laIn.requestedDepth = VpMotion::LaneAhead::kDepthMin;
					laIn.queuedAfterNext = 1;
					engine.UpdateLaneAhead(laIn, presentedSeq, /*originalPathway=*/false);
					Assert::IsTrue(engine.LaneAheadRegistered(), L"GAP-18: P3 lane-ahead job must register with SpareHost");

					spare.NotePresented(presentedSeq, false);
					spare.SetBudget(8.0);
					spare.Fire(VpSkeleton::SpareTrigger::PostPresentNoExtras);
				};

				// Present frame 10 -> post-present spare slot produces MadeHere pair (11, 12) in ahead.MutableRing().
				produceSlotPairAfter(10u);
				Assert::AreEqual<size_t>(1u, slotEstimatedPairs.size(), L"GAP-18: SpareHost slot job executed fake matcher");
				Assert::IsTrue(ahead.Pending() && ahead.MutableRing().Held() == 1,
					L"GAP-18: MadeHere entry (11, 12) held in AheadSchedule::MutableRing");
				Assert::IsTrue(engine.HasLaneAheadAtRender(11u, 12u),
					L"GAP-18: VectorEngine::HasLaneAheadAtRender sees MadeHere pair (11, 12)");
				Assert::AreEqual<unsigned long long>(1ull, engine.P3AheadCounts().slotMade);

				auto runPolicyStep = [&](uint64_t srcSeq, uint64_t nextSeq, bool warpRendered, int& outConsumedSlot) {
					outConsumedSlot = -1;
					Facts f;
					f.activeSettings.dejudderStrength = 1.0;
					f.sourceHz = 24.0;
					f.measuredDisplayHz = 60.0;
					f.sourceSequence = srcSeq;
					f.haveNext = true;
					f.nextMatches = true;
					f.planeFormatsUsable = true;

					DejudderDecisionRunner::Rig rig;
					rig.Begin(f);
					rig.Run();
					Assert::IsTrue(rig.outcome == Outcome::PairCheck, L"24p->60Hz film pair enters PairCheck");
					Assert::IsTrue(rig.st.dejudderExtrasAllowed, L"24p->60Hz film pair enables de-judder extras");

					const bool laneAheadPending = engine.HasLaneAheadAtRender(srcSeq, nextSeq);
					const bool renderedWarpEligible = !rig.st.dejudderExtrasAllowed ||
						(warpRendered && !rig.st.interpolating);
					const bool consumed = renderedWarpEligible &&
						engine.ConsumeLaneAheadAtRender(srcSeq, nextSeq, engine.motionValidity.Epoch(), &outConsumedSlot);
					if (!consumed && laneAheadPending && !renderedWarpEligible)
						engine.DiscardLaneAheadAtRender(VpMotion::LaneAhead::DiscardCause::PictureChanged);
					return consumed;
				};

				// Arm A (!renderedWarpEligible: dejudderWarpRendered == false while extras are allowed): discards with PictureChanged.
				int slotA = -1;
				Assert::IsFalse(runPolicyStep(11u, 12u, /*warpRendered=*/false, slotA));
				Assert::AreEqual(0, ahead.MutableRing().Held(),
					L"GAP-18: !renderedWarpEligible discards pending MadeHere entry from ring");
				Assert::IsFalse(ahead.Pending());
				Assert::IsFalse(engine.HasLaneAheadAtRender(11u, 12u));
				Assert::AreEqual<unsigned long long>(1ull, ahead.Discarded(VpMotion::LaneAhead::DiscardCause::PictureChanged),
					L"GAP-18: DiscardCause::PictureChanged incremented on !renderedWarpEligible");

				// Arm B (negative control, renderedWarpEligible: dejudderWarpRendered == true): consumes MadeHere entry without discard.
				produceSlotPairAfter(11u);
				Assert::IsTrue(engine.HasLaneAheadAtRender(12u, 13u));
				int slotB = -1;
				Assert::IsTrue(runPolicyStep(12u, 13u, /*warpRendered=*/true, slotB),
					L"GAP-18 negative control: renderedWarpEligible consumes MadeHere pair (12, 13)");
				Assert::IsTrue(slotB >= 0);
				Assert::AreEqual<unsigned long long>(1ull, ahead.Discarded(VpMotion::LaneAhead::DiscardCause::PictureChanged),
					L"GAP-18 negative control: PictureChanged discard count unchanged when renderedWarpEligible");
			}

			// 2. Real RunDejudderDecision + VectorEngine::motionValidity mid-estimate invalidation guard
			{
				Dejudder::AheadSchedule ahead;
				VpMotion::VectorEngine engine;
				uint64_t dejudderEstimatedSequence = 0u;
				uint64_t dejudderEstimatedEpoch = 0u;

				auto drivePairEstimate = [&](uint64_t srcSeq, uint64_t nextSeq, const std::function<bool(uint64_t*)>& runEstimate) {
					engine.motionValidity.NoteKept(srcSeq, MotionValidity::Cause::DriftDrop);
					Facts f;
					f.activeSettings.dejudderStrength = 1.0;
					f.sourceHz = 24.0;
					f.measuredDisplayHz = 60.0;
					f.sourceSequence = srcSeq;
					f.haveNext = true;
					f.nextMatches = true;
					f.planeFormatsUsable = true;
					f.dejudderEstimatedSequence = dejudderEstimatedSequence;

					DejudderDecisionRunner::Rig rig;
					rig.Begin(f);
					rig.Run();
					Assert::IsTrue(rig.outcome == Outcome::PairCheck);
					Assert::IsTrue(engine.motionValidity.PairServes(
						srcSeq, nextSeq, engine.motionValidity.EpochOfLastKept(), engine.motionValidity.Epoch()));

					uint64_t usedEstimateEpoch = engine.motionValidity.Epoch();
					if (runEstimate(&usedEstimateEpoch))
					{
						if (engine.motionValidity.Current(usedEstimateEpoch))
						{
							dejudderEstimatedSequence = srcSeq;
							dejudderEstimatedEpoch = usedEstimateEpoch;
							ahead.NoteEpoch(usedEstimateEpoch);
						}
					}
				};

				// Clean estimate callback (negative control): stamps sequence and epoch.
				const uint64_t cleanEpoch = engine.motionValidity.Epoch();
				drivePairEstimate(11u, 12u, [](uint64_t*) { return true; });
				Assert::AreEqual<uint64_t>(11u, dejudderEstimatedSequence);
				Assert::AreEqual<uint64_t>(cleanEpoch, dejudderEstimatedEpoch);

				// Mid-estimate invalidation callback: advances motionValidity epoch before returning true -> stale stamp rejected!
				drivePairEstimate(12u, 13u, [&](uint64_t*) {
					engine.motionValidity.Invalidate(MotionValidity::Cause::Seek);
					return true;
				});
				Assert::AreEqual<uint64_t>(11u, dejudderEstimatedSequence,
					L"GAP-18: mid-estimate MotionValidity invalidation must reject stale dejudderEstimatedSequence stamp");
				Assert::AreEqual<uint64_t>(cleanEpoch, dejudderEstimatedEpoch,
					L"GAP-18: mid-estimate MotionValidity invalidation must reject stale dejudderEstimatedEpoch stamp");
			}

			// 3. Renderer-DLL host TU contract verification on DejudderPolicyRunnerHost.cpp and PhaseTimeline.inl
			//    (compiled strictly into VpvRendererCommon.items.props, verified directly against production source).
			{
				std::string filePath = __FILE__;
				std::replace(filePath.begin(), filePath.end(), '/', '\\');
				const size_t testsPos = filePath.rfind("\\tests\\");
				Assert::IsTrue(testsPos != std::string::npos);
				const std::string consumersDir = filePath.substr(0, testsPos + 1);
				auto readText = [](const std::string& p) {
					std::ifstream in(p, std::ios::binary);
					Assert::IsTrue(in.good(), L"Expected motion consumers production source file to be readable");
					return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				};

				auto isIdentChar = [](char c) -> bool {
					return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
						(c >= '0' && c <= '9') || c == '_';
				};
				auto isHexDigit = [](char c) -> bool {
					return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
				};
				auto isRawStringStart = [&](const std::string& src, size_t i) -> bool {
					if (i >= src.size() || src[i] != 'R' || i + 1 >= src.size() || src[i + 1] != '"')
						return false;
					if (i == 0 || !isIdentChar(src[i - 1]))
						return true;
					if (src[i - 1] == 'L' || src[i - 1] == 'u' || src[i - 1] == 'U')
						return i == 1 || !isIdentChar(src[i - 2]);
					if (i >= 2 && src[i - 2] == 'u' && src[i - 1] == '8')
						return i == 2 || !isIdentChar(src[i - 3]);
					return false;
				};
				auto skipQuotedLiteral = [&](const std::string& src, size_t i) -> size_t {
					if (i >= src.size())
						return std::string::npos;
					const char ch = src[i];
					if (isRawStringStart(src, i))
					{
						// Raw string literal [L|u|U|u8]R"delim(...)delim"
						const size_t openParen = src.find('(', i + 2);
						if (openParen != std::string::npos)
						{
							const std::string rawDelim = src.substr(i + 2, openParen - (i + 2));
							bool validDelim = rawDelim.size() <= size_t(16);
							for (char dc : rawDelim)
							{
								if (dc == ' ' || dc == '\t' || dc == '\r' || dc == '\n' ||
									dc == '\v' || dc == '\f' || dc == '\\' || dc == ')')
								{
									validDelim = false;
									break;
								}
							}
							if (validDelim)
							{
								const std::string closeDelim = ")" + rawDelim + "\"";
								const size_t closePos = src.find(closeDelim, openParen + 1);
								if (closePos != std::string::npos)
									return closePos + closeDelim.size() - 1;
							}
						}
					}
					if (ch == '"' || ch == '\'')
					{
						if (ch == '\'' && i > 0)
						{
							// Walk the preceding token backward so C++14 digit separators (e.g. 1'000, 0x1'a'b, .5'0,
							// 1e1'0, 0b1'0101) stay numeric while char literals after keywords/prefixes (e.g. case'{',
							// case'"':, else'a', u8'x', L'x') are skipped as quoted literals.
							size_t k = i;
							while (k > 0)
							{
								if (isIdentChar(src[k - 1]))
									--k;
								else if (src[k - 1] == '\'' && k >= 2 && isHexDigit(src[k - 2]))
									k -= 2;
								else
									break;
							}
							if (k < i && ((src[k] >= '0' && src[k] <= '9') ||
								((src[k] == 'e' || src[k] == 'E') && k >= 2 && src[k - 1] == '.' && src[k - 2] >= '0' && src[k - 2] <= '9')))
								return std::string::npos;
						}
						const char quote = ch;
						for (size_t j = i + 1; j < src.size(); ++j)
						{
							if (src[j] == '\\' && j + 1 < src.size())
								++j;
							else if (src[j] == quote)
								return j;
						}
						return src.size() - 1;
					}
					return std::string::npos;
				};
				auto stripComments = [&](const std::string& src) -> std::string {
					std::string out;
					out.reserve(src.size());
					auto pushSpace = [&]() {
						if (out.empty() || out.back() != ' ')
							out.push_back(' ');
					};
					for (size_t i = 0; i < src.size(); ++i)
					{
						const size_t litEnd = skipQuotedLiteral(src, i);
						if (litEnd != std::string::npos)
						{
							out.append(src, i, litEnd - i + 1);
							i = litEnd;
							continue;
						}
						const char ch = src[i];
						if (i + 1 < src.size() && ch == '/' && src[i + 1] == '/')
						{
							i += 2;
							while (i < src.size())
							{
								if (src[i] == '\n')
								{
									const size_t prev = (i > 0 && src[i - 1] == '\r') ? i - 1 : i;
									if (prev == 0 || src[prev - 1] != '\\')
										break;
								}
								++i;
							}
							pushSpace();
							continue;
						}
						if (i + 1 < src.size() && ch == '/' && src[i + 1] == '*')
						{
							i += 2;
							while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) ++i;
							if (i + 1 < src.size()) ++i;
							else i = src.size();
							pushSpace();
							continue;
						}
						if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f')
							pushSpace();
						else
							out.push_back(ch);
					}
					return out;
				};
				auto findMatching = [&](const std::string& src, size_t openPos, char openCh, char closeCh) -> size_t {
					if (openPos == std::string::npos || openPos >= src.size() || src[openPos] != openCh)
						return std::string::npos;
					int depth = 0;
					for (size_t i = openPos; i < src.size(); ++i)
					{
						const size_t litEnd = skipQuotedLiteral(src, i);
						if (litEnd != std::string::npos)
						{
							i = litEnd;
							continue;
						}
						if (src[i] == openCh) ++depth;
						else if (src[i] == closeCh && --depth == 0) return i;
					}
					return std::string::npos;
				};
				auto splitCallArgs = [&](const std::string& src, size_t openParen, size_t closeParen) -> std::vector<std::string> {
					std::vector<std::string> args;
					int parenDepth = 0;
					int braceDepth = 0;
					int bracketDepth = 0;
					size_t start = openParen + 1;
					auto pushTrimmed = [&](size_t from, size_t to) {
						while (from < to && src[from] == ' ') ++from;
						while (to > from && src[to - 1] == ' ') --to;
						args.push_back(src.substr(from, to - from));
					};
					for (size_t i = openParen + 1; i < closeParen; ++i)
					{
						const size_t litEnd = skipQuotedLiteral(src, i);
						if (litEnd != std::string::npos)
						{
							i = litEnd;
							continue;
						}
						const char ch = src[i];
						if (ch == '(') ++parenDepth;
						else if (ch == ')') --parenDepth;
						else if (ch == '{') ++braceDepth;
						else if (ch == '}') --braceDepth;
						else if (ch == '[') ++bracketDepth;
						else if (ch == ']') --bracketDepth;
						else if (ch == ',' && parenDepth == 0 && braceDepth == 0 && bracketDepth == 0)
						{
							pushTrimmed(start, i);
							start = i + 1;
						}
					}
					if (start < closeParen || !args.empty())
						pushTrimmed(start, closeParen);
					return args;
				};

				const std::string policyHostSrc = stripComments(readText(consumersDir + "DejudderPolicyRunnerHost.cpp"));
				const size_t policyAt = policyHostSrc.find("void VpvHostAccess::ImplState::RunDejudderPolicy(");
				Assert::IsTrue(policyAt != std::string::npos, L"RunDejudderPolicy definition must exist in DejudderPolicyRunnerHost.cpp");
				const size_t policyEnd = policyHostSrc.find("void VpvHostAccess::ImplFn::LogInterpolationDecision(", policyAt);
				Assert::IsTrue(policyEnd != std::string::npos, L"LogInterpolationDecision boundary must exist after RunDejudderPolicy");
				const std::string policyBody = policyHostSrc.substr(policyAt, policyEnd - policyAt);
				const std::string discardIfHeader = "else if (laneAheadPending && !renderedWarpEligible)";
				const size_t discardIfAt = policyBody.find(discardIfHeader);
				Assert::IsTrue(discardIfAt != std::string::npos,
					L"GAP-18: RunDejudderPolicy must branch on else if (laneAheadPending && !renderedWarpEligible)");
				size_t discardOpen = discardIfAt + discardIfHeader.size();
				while (discardOpen < policyBody.size() && policyBody[discardOpen] == ' ') ++discardOpen;
				const size_t discardClose = findMatching(policyBody, discardOpen, '{', '}');
				Assert::IsTrue(discardClose != std::string::npos,
					L"GAP-18: else if (laneAheadPending && !renderedWarpEligible) block must close cleanly");
				const std::string discardBlock = policyBody.substr(discardOpen, discardClose - discardOpen + 1);
				Assert::IsTrue(
					discardBlock.find("vectorEngine.DiscardLaneAheadAtRender(VpMotion::LaneAhead::DiscardCause::PictureChanged);") != std::string::npos,
					L"GAP-18: RunDejudderPolicy must discard pending lane-ahead pair with DiscardCause::PictureChanged when !renderedWarpEligible");
				const size_t commitAt = policyBody.find("VpMotion::CommitEstimateResult(");
				Assert::IsTrue(commitAt != std::string::npos,
					L"GAP-18: RunDejudderPolicy must commit estimate results through VpMotion::CommitEstimateResult");
				const size_t commitOpen = policyBody.find('(', commitAt);
				const size_t commitClose = findMatching(policyBody, commitOpen, '(', ')');
				Assert::IsTrue(commitClose != std::string::npos,
					L"GAP-18: VpMotion::CommitEstimateResult call must close cleanly inside RunDejudderPolicy");
				const std::vector<std::string> commitArgs = splitCallArgs(policyBody, commitOpen, commitClose);
				Assert::IsTrue(commitArgs.size() == 7u &&
					commitArgs[0] == "motionValidity" &&
					commitArgs[1] == "usedEstimateEpoch" &&
					commitArgs[2] == "analysisEstimate" &&
					commitArgs[3] == "vectorEngine.WorkCounters().analysisEstimates" &&
					commitArgs[4] == "sourceSequence" &&
					commitArgs[5] == "dejudderEstimatedSequence" &&
					commitArgs[6] == "dejudderEstimatedEpoch",
					L"GAP-18: RunDejudderPolicy must pass motionValidity, usedEstimateEpoch, analysisEstimate, vectorEngine.WorkCounters().analysisEstimates, sourceSequence, dejudderEstimatedSequence, and dejudderEstimatedEpoch to VpMotion::CommitEstimateResult");

				const std::string phaseSrc = stripComments(readText(consumersDir + "PhaseTimeline.inl"));
				const size_t phaseAt = phaseSrc.find("bool VpvHostAccess::ImplFn::RunVpPhaseInterpolation(");
				Assert::IsTrue(phaseAt != std::string::npos, L"RunVpPhaseInterpolation definition must exist in PhaseTimeline.inl");
				const size_t nextFn = phaseSrc.find("double VpvHostAccess::ImplState::TimelineDisplayHz()", phaseAt);
				Assert::IsTrue(nextFn != std::string::npos, L"TimelineDisplayHz boundary must exist after RunVpPhaseInterpolation");
				const std::string phaseBody = phaseSrc.substr(phaseAt, nextFn - phaseAt);
				const std::string sanitizeStmt = "const double dtSec = VpMotion::SanitizedFrameDtSec(self.dejudderSourceHz);";
				const size_t sanitizeAt = phaseBody.find(sanitizeStmt);
				const size_t drainAt = phaseBody.find("self.fastObjectsHost.DrainReadyForFrame(");
				Assert::IsTrue(sanitizeAt != std::string::npos,
					L"GAP-18: RunVpPhaseInterpolation must assign const double dtSec = VpMotion::SanitizedFrameDtSec(self.dejudderSourceHz);");
				Assert::IsTrue(drainAt != std::string::npos && sanitizeAt < drainAt,
					L"GAP-18: RunVpPhaseInterpolation must sanitize dtSec before calling DrainReadyForFrame");
				const size_t sanitizeEnd = sanitizeAt + sanitizeStmt.size();
				const std::string betweenSanitizeAndDrain = phaseBody.substr(sanitizeEnd, drainAt - sanitizeEnd);
				Assert::IsTrue(
					betweenSanitizeAndDrain.find('}') == std::string::npos &&
					betweenSanitizeAndDrain.find("dtSec") == std::string::npos,
					L"GAP-18: sanitized dtSec must stay in scope and unshadowed until DrainReadyForFrame");
				const size_t drainOpen = phaseBody.find('(', drainAt);
				const size_t drainClose = findMatching(phaseBody, drainOpen, '(', ')');
				Assert::IsTrue(drainClose != std::string::npos,
					L"GAP-18: self.fastObjectsHost.DrainReadyForFrame call must close cleanly inside RunVpPhaseInterpolation");
				const std::vector<std::string> drainArgs = splitCallArgs(phaseBody, drainOpen, drainClose);
				Assert::IsTrue(drainArgs.size() == 4u &&
					drainArgs[2] == "self.dejudderExtras.vpPhaseSeqA" &&
					drainArgs[3] == "dtSec",
					L"GAP-18: RunVpPhaseInterpolation must pass self.dejudderExtras.vpPhaseSeqA and sanitized dtSec to DrainReadyForFrame");
			}

			// 4. Behavioral runtime tests of the shared production helpers called by RunDejudderPolicy & RunVpPhaseInterpolation.
			{
				// SanitizedFrameDtSec: positive control and non-finite / non-positive sanitization.
				Assert::AreEqual(1.0 / 24.0, VpMotion::SanitizedFrameDtSec(24.0), 1e-12,
					L"GAP-18: valid 24 Hz rate must produce exact frame duration");
				Assert::AreEqual(0.0, VpMotion::SanitizedFrameDtSec(0.0), 0.0,
					L"GAP-18: zero dejudderSourceHz must sanitize to dtSec = 0.0");
				Assert::AreEqual(0.0, VpMotion::SanitizedFrameDtSec(-24.0), 0.0,
					L"GAP-18: negative dejudderSourceHz must sanitize to dtSec = 0.0");
				Assert::AreEqual(0.0, VpMotion::SanitizedFrameDtSec(std::numeric_limits<double>::quiet_NaN()), 0.0,
					L"GAP-18: NaN dejudderSourceHz must sanitize to dtSec = 0.0");
				Assert::AreEqual(0.0, VpMotion::SanitizedFrameDtSec(std::numeric_limits<double>::infinity()), 0.0,
					L"GAP-18: +Inf dejudderSourceHz must sanitize to dtSec = 0.0");
				Assert::AreEqual(0.0, VpMotion::SanitizedFrameDtSec(-std::numeric_limits<double>::infinity()), 0.0,
					L"GAP-18: -Inf dejudderSourceHz must sanitize to dtSec = 0.0");

				// CommitEstimateResult: current epoch commits and increments analysisEstimates; stale epoch rejects both.
				MotionValidity::State validity;
				const uint64_t okEpoch = validity.Epoch();
				uint64_t analysisCount = 0;
				uint64_t stampedSeq = 0;
				uint64_t stampedEpoch = 0;
				Assert::IsTrue(VpMotion::CommitEstimateResult(
					validity, okEpoch, true, analysisCount, 42u, stampedSeq, stampedEpoch),
					L"GAP-18: current epoch must commit estimate result");
				Assert::AreEqual<uint64_t>(1u, analysisCount);
				Assert::AreEqual<uint64_t>(42u, stampedSeq);
				Assert::AreEqual<uint64_t>(okEpoch, stampedEpoch);

				validity.Invalidate(MotionValidity::Cause::Seek);
				Assert::IsFalse(VpMotion::CommitEstimateResult(
					validity, okEpoch, true, analysisCount, 43u, stampedSeq, stampedEpoch),
					L"GAP-18: stale epoch must reject estimate commit");
				Assert::AreEqual<uint64_t>(1u, analysisCount,
					L"GAP-18: rejected stale estimate must NOT increment analysisEstimates");
				Assert::AreEqual<uint64_t>(42u, stampedSeq);
				Assert::AreEqual<uint64_t>(okEpoch, stampedEpoch);
			}
		}
	};
}
