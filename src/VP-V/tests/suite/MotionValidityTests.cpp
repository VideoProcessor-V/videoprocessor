#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/Indicator.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>

#include <memory>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// docs/VP-interpolator-50-60-plan.md step 1 (owner 2026-10-14, [[vp-vector-validity]]):
// one vectors-valid state, invalidated at every discontinuity; every consumer of
// the vectors falls back until a fresh contiguous pair in the current epoch.
namespace MotionValidityTest
{
	using MotionValidity::Cause;
	using MotionValidity::Continuity;

	// A local copy: passing the static constexpr member by reference would odr-use it (C++14).
	static const uint64_t kInitial = MotionValidity::State::kInitialEpoch;
	static const size_t kCauses = MotionValidity::kCauseCount;

	static const Cause kAllCauses[] = {
		Cause::Resync, Cause::QueueReset, Cause::Gap, Cause::CadenceRepeat, Cause::DriftDrop,
		Cause::SmoothMotionMix, Cause::RebaseChange, Cause::SourceFormatChange, Cause::Seek,
		Cause::MotionSourceChange, Cause::SettingsChange,
	};

	TEST_CLASS(MotionValidityTests)
	{
	public:
		// ---- C2a-F 1: SpanStatus(a, b) - Unknown unbound, Invalid across any resync / drop / settings-stamp change, Valid otherwise;
		// spans of 1, 2 and a whole GOP (I to I, doc 99 s12 item 8: here frames 1..25 and 10..34). ----
		typedef MotionValidity::State::SpanState Span;

		static std::shared_ptr<VpIndicator::Indicator> BoundIndicator(MotionValidity::State& state)
		{
			auto ind = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
			state.Bind(ind);
			ind->SealAndObserve(1);
			ind->SealAndObserve(2);
			return ind;
		}

		// The change at 10 stamps frames >= 10: every span (a, b) with a < 10 <= b is Invalid, the others Valid.
		static void ExpectSplitAt10(const MotionValidity::State& state, bool acrossLoss, Span across)
		{
			Assert::IsTrue(state.SpanStatus(9, 10, acrossLoss) == across, L"span 1 across");
			Assert::IsTrue(state.SpanStatus(8, 10, acrossLoss) == across, L"span 2 across (change at b)");
			Assert::IsTrue(state.SpanStatus(9, 11, acrossLoss) == across, L"span 2 across (change inside)");
			Assert::IsTrue(state.SpanStatus(1, 25, acrossLoss) == across, L"GOP across");
			Assert::IsTrue(state.SpanStatus(8, 9, acrossLoss) == Span::Valid, L"span 1 before");
			Assert::IsTrue(state.SpanStatus(10, 11, acrossLoss) == Span::Valid, L"span 1 after");
			Assert::IsTrue(state.SpanStatus(7, 9, acrossLoss) == Span::Valid, L"span 2 before");
			Assert::IsTrue(state.SpanStatus(10, 12, acrossLoss) == Span::Valid, L"span 2 after");
			Assert::IsTrue(state.SpanStatus(1, 9, acrossLoss) == Span::Valid, L"GOP-length run before");
			Assert::IsTrue(state.SpanStatus(10, 34, acrossLoss) == Span::Valid, L"GOP after");
			Assert::AreEqual(across == Span::Valid, state.StampsAgree(9, 11, acrossLoss), L"StampsAgree == (SpanStatus == Valid)");
		}

		TEST_METHOD(SpanStatusUnboundIsUnknownAndStampsAgreeIsNeverTrue)
		{
			MotionValidity::State state;
			Assert::IsTrue(state.SpanStatus(1, 2) == Span::Unknown, L"span 1");
			Assert::IsTrue(state.SpanStatus(1, 3) == Span::Unknown, L"span 2");
			Assert::IsTrue(state.SpanStatus(1, 25) == Span::Unknown, L"GOP");
			Assert::IsTrue(state.SpanStatus(1, 25, true) == Span::Unknown, L"gap-fill form");
			Assert::IsFalse(state.StampsAgree(1, 2), L"unbound: never true");
			Assert::IsFalse(state.StampsAgree(1, 25, true), L"unbound: never true (gap-fill form)");
			Assert::IsTrue(state.PairValidAt(1, 2), L"Unknown refuses nothing: the epoch form decides unbound");
			Assert::IsFalse(state.PairValidAt(1, 3), L"adjacency still holds unbound");
			// Bound, then unbound again: Unknown once more.
			auto ind = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
			state.Bind(ind);
			Assert::IsTrue(state.SpanStatus(1, 2) == Span::Valid, L"bound: the stamps vouch");
			state.Unbind();
			Assert::IsTrue(state.SpanStatus(1, 2) == Span::Unknown, L"unbound again");
		}

		// WAIVER-U7ACC-VECTOR-VETO (owner ruling Q5): a CONFIRMED cut at b refuses the pair (a, b) and is counted; the seam is
		// process-wide, so the test restores whatever was bound before it.
		static bool CutAtFive(uint64_t seq) { return seq == 5; }
		TEST_METHOD(AConfirmedCutRefusesThePairEndingOnItAndIsCounted)
		{
			auto& reader = MotionValidity::State::ConfirmedCutReader();
			struct ConfirmedCutReaderRestore
			{
				std::atomic<MotionValidity::State::ConfirmedCutFn>& target;
				MotionValidity::State::ConfirmedCutFn saved;
				explicit ConfirmedCutReaderRestore(std::atomic<MotionValidity::State::ConfirmedCutFn>& r)
					: target(r), saved(r.load()) {}
				~ConfirmedCutReaderRestore() { target.store(saved); }
			} restore(reader);
			MotionValidity::State state;
			reader.store(&CutAtFive);
			const bool cutPair = state.PairValidAt(4, 5);
			const bool nextPair = state.PairValidAt(5, 6);
			const bool farPair = state.PairValidAt(4, 6);
			const uint64_t refusals = state.ConfirmedCutRefusals();
			reader.store(restore.saved);
			Assert::IsFalse(cutPair, L"the pair across the confirmed cut is refused");
			Assert::IsTrue(nextPair, L"the pair after the cut is valid");
			Assert::IsFalse(farPair, L"adjacency refuses first (not counted as a cut refusal)");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(refusals), L"one refusal, counted");
			reader.store(nullptr);
			Assert::IsTrue(state.PairValidAt(4, 5), L"no reader: the cut seam refuses nothing");
		}

		TEST_METHOD(SpanStatusIsValidForSpansOfOneTwoAndAGopWithoutChange)
		{
			MotionValidity::State state;
			auto ind = BoundIndicator(state);
			Assert::IsTrue(state.SpanStatus(1, 2) == Span::Valid, L"span 1");
			Assert::IsTrue(state.SpanStatus(1, 3) == Span::Valid, L"span 2");
			Assert::IsTrue(state.SpanStatus(1, 25) == Span::Valid, L"GOP");
			Assert::IsTrue(state.SpanStatus(1, 25, true) == Span::Valid, L"GOP, gap-fill form");
			Assert::IsTrue(state.StampsAgree(1, 25));
		}

		TEST_METHOD(SpanStatusIsInvalidAcrossAResyncOrSeek)
		{
			const VpResync::Cause causes[] = { VpResync::Cause::RendererReset, VpResync::Cause::FileDiscontinuity };
			for (const VpResync::Cause cause : causes)
			{
				MotionValidity::State state;
				auto ind = BoundIndicator(state);
				ind->Advance(VpIndicator::kFull, cause, 10);
				ExpectSplitAt10(state, false, Span::Invalid);
				ExpectSplitAt10(state, true, Span::Invalid);   // a FULL is never bridged
			}
		}

		TEST_METHOD(SpanStatusIsInvalidAcrossADrop)
		{
			const VpResync::Cause causes[] = { VpResync::Cause::OverflowDrop, VpResync::Cause::MissedFrames };
			for (const VpResync::Cause cause : causes)
			{
				MotionValidity::State state;
				auto ind = BoundIndicator(state);
				ind->Advance(VpIndicator::kContinuity, cause, 10, 1);
				ExpectSplitAt10(state, false, Span::Invalid);
				ExpectSplitAt10(state, true, Span::Valid);   // the gap-fill pair bridges the loss it is made for
			}
		}

		TEST_METHOD(SpanStatusIsInvalidAcrossASettingsStampChange)
		{
			MotionValidity::State state;
			auto ind = BoundIndicator(state);
			ind->Advance(VpIndicator::kSettingsMotion, VpResync::Cause::SettingsApply, 10);
			ExpectSplitAt10(state, false, Span::Invalid);
			ExpectSplitAt10(state, true, Span::Invalid);   // settings[motion] is never bridged
		}

		TEST_METHOD(EveryCauseMovesTheEpochAndIsCountedOnItsOwn)
		{
			Assert::AreEqual(kCauses, sizeof(kAllCauses) / sizeof(kAllCauses[0]));
			MotionValidity::State state;
			Assert::AreEqual(kInitial, state.Epoch());
			uint64_t expectedEpoch = state.Epoch();
			for (size_t i = 0; i < MotionValidity::kCauseCount; ++i)
			{
				const Cause cause = kAllCauses[i];
				const uint64_t before = state.Epoch();
				// A pair taken just before the invalidation...
				Assert::IsTrue(state.PairValid(10, 11, before, before));
				const uint64_t after = state.Invalidate(cause);
				++expectedEpoch;
				Assert::AreEqual(expectedEpoch, after);
				Assert::AreEqual(after, state.Epoch());
				Assert::AreEqual(state.Epoch(), state.Generation(), L"the motion generation is the epoch");
				// ...is stale after it, whatever the cause.
				const std::string name = MotionValidity::Name(cause);
				const std::wstring message = L"stale after " + std::wstring(name.begin(), name.end());
				Assert::IsFalse(state.PairValid(10, 11, before, before), message.c_str());
				Assert::IsTrue(state.LastCause() == cause);
				for (size_t j = 0; j < MotionValidity::kCauseCount; ++j)
					Assert::AreEqual(j <= i ? 1ull : 0ull, static_cast<unsigned long long>(state.Count(kAllCauses[j])));
			}
			Assert::AreEqual(static_cast<unsigned long long>(MotionValidity::kCauseCount),
				static_cast<unsigned long long>(state.Total()));
		}

		TEST_METHOD(OnlyResyncAndFormatChangeRelease)
		{
			for (Cause cause : kAllCauses)
				Assert::AreEqual(cause == Cause::Resync || cause == Cause::SourceFormatChange,
					MotionValidity::ReleasesResources(cause));
		}

		TEST_METHOD(TheStreamGenerationMovesOnlyOnStreamRestarts)
		{
			MotionValidity::State state;
			uint64_t expected = kInitial;
			Assert::AreEqual(expected, state.StreamGeneration(), L"today's motionGeneration starts at 1");
			for (Cause cause : kAllCauses)
			{
				state.Invalidate(cause);
				if (cause == Cause::Resync || cause == Cause::QueueReset || cause == Cause::Seek ||
					cause == Cause::SourceFormatChange)
					++expected;
				Assert::AreEqual(expected, state.StreamGeneration());
			}
			Assert::AreEqual(kInitial + 4, state.StreamGeneration());
			Assert::AreEqual(kInitial + MotionValidity::kCauseCount, state.Epoch());
		}

		TEST_METHOD(ConsumeReportsTheChangeOnceWithReleaseAndCause)
		{
			MotionValidity::State state;
			uint64_t seen = state.Epoch();
			Assert::IsFalse(state.Consume(seen).changed, L"nothing happened");

			state.Invalidate(Cause::Gap);
			auto p = state.Consume(seen);
			Assert::IsTrue(p.changed);
			Assert::IsFalse(p.release, L"a gap forgets history, it does not release");
			Assert::IsTrue(p.cause == Cause::Gap);
			Assert::AreEqual(1ull, static_cast<unsigned long long>(p.invalidations));
			Assert::IsFalse(state.Consume(seen).changed, L"reported once");

			state.Invalidate(Cause::Gap);
			state.Invalidate(Cause::Resync);
			state.Invalidate(Cause::DriftDrop);
			p = state.Consume(seen);
			Assert::IsTrue(p.changed);
			Assert::IsTrue(p.release, L"a resync among them releases");
			Assert::IsTrue(p.cause == Cause::DriftDrop, L"the most recent cause, for the log");
			Assert::AreEqual(3ull, static_cast<unsigned long long>(p.invalidations));
			Assert::AreEqual(state.Epoch(), seen);

			state.Invalidate(Cause::Seek);
			p = state.Consume(seen);
			Assert::IsTrue(p.changed);
			Assert::IsFalse(p.release, L"the release was taken already");
		}

		TEST_METHOD(APairIsValidOnlyInsideOneCurrentEpochAndAdjacent)
		{
			MotionValidity::State state;
			const uint64_t e1 = state.Epoch();
			Assert::IsTrue(state.PairValid(5, 6, e1, e1));
			Assert::IsFalse(state.PairValid(5, 7, e1, e1), L"a hole: not adjacent");
			Assert::IsFalse(state.PairValid(6, 6, e1, e1), L"a repeat is not a pair");
			Assert::IsFalse(state.PairValid(6, 5, e1, e1), L"backwards");
			Assert::IsFalse(state.PairValid(0, 1, e1, e1), L"sequence 0 is none");
			Assert::IsFalse(state.PairValid(5, 6, e1, e1, false), L"the caller's break (gapBefore)");
			Assert::IsFalse(state.PairValid(5, 6, 0, 0), L"epoch 0 is none");

			const uint64_t e2 = state.Invalidate(Cause::Gap);
			Assert::IsFalse(state.PairValid(5, 6, e1, e2), L"across the invalidation");
			Assert::IsFalse(state.PairValid(5, 6, e1, e1), L"the old epoch");
			Assert::IsTrue(state.PairValid(7, 8, e2, e2), L"a fresh pair in the new epoch");
			Assert::IsFalse(state.PairValid(7, 8, e2 + 1, e2 + 1), L"a future epoch is not current");
		}

		TEST_METHOD(KeptRunExcludesRepeatsAndBreaksOnHoles)
		{
			MotionValidity::State state;
			Assert::IsTrue(state.NoteKept(100) == Continuity::First);
			Assert::IsTrue(state.NoteKept(101) == Continuity::Contiguous);
			Assert::IsTrue(state.KeptPairValid(100, 101));
			// 3:2-style cadence repeats: the same sequence again, excluded.
			Assert::IsTrue(state.NoteKept(101) == Continuity::Repeat);
			Assert::IsTrue(state.NoteKept(101) == Continuity::Repeat);
			Assert::IsTrue(state.KeptPairValid(100, 101), L"a repeat does not break the pair");
			Assert::IsTrue(state.NoteKept(102) == Continuity::Contiguous, L"adjacent after the repeats");
			Assert::IsTrue(state.KeptPairValid(101, 102));
			Assert::AreEqual(2ull, static_cast<unsigned long long>(state.Repeats()));
			Assert::AreEqual(0ull, static_cast<unsigned long long>(state.Total()), L"repeats are not invalidations");

			// A drift correction drop: 103 never shown.
			const uint64_t before = state.Epoch();
			Assert::IsTrue(state.NoteKept(104, Cause::DriftDrop) == Continuity::Break);
			Assert::AreEqual(before + 1, state.Epoch());
			Assert::AreEqual(1ull, static_cast<unsigned long long>(state.Count(Cause::DriftDrop)));
			Assert::IsFalse(state.KeptPairValid(102, 104));
			Assert::IsFalse(state.KeptPairValid(103, 104));
			Assert::IsFalse(state.PairValid(102, 103, before, before), L"pairs from before the drop are stale");
			Assert::IsTrue(state.NoteKept(105) == Continuity::Contiguous);
			Assert::IsTrue(state.KeptPairValid(104, 105), L"the new run pairs again");
			Assert::AreEqual(state.Epoch(), state.EpochOfLastKept());

			// A step back (a new queue generation reusing nothing) also breaks.
			Assert::IsTrue(state.NoteKept(50) == Continuity::Break);
			Assert::AreEqual(1ull, static_cast<unsigned long long>(state.Count(Cause::Gap)));
			Assert::IsTrue(state.NoteKept(0) == Continuity::First, L"sequence 0 is ignored");
			Assert::AreEqual(50ull, static_cast<unsigned long long>(state.LastKept()));
		}

		TEST_METHOD(AnInvalidationRestartsTheKeptRunWithoutAnotherCount)
		{
			MotionValidity::State state;
			state.NoteKept(10);
			state.NoteKept(11);
			state.Invalidate(Cause::Resync);
			Assert::IsFalse(state.KeptPairValid(10, 11), L"the run before the resync is stale");
			Assert::IsTrue(state.NoteKept(11) == Continuity::Repeat, L"the same frame shown again is its repeat");
			Assert::IsTrue(state.NoteKept(12) == Continuity::Contiguous);
			Assert::IsTrue(state.KeptPairValid(11, 12), L"a fresh pair in the new epoch");
			state.Invalidate(Cause::Seek);
			Assert::IsTrue(state.NoteKept(500) == Continuity::First, L"already invalidated: a new run, not a break");
			Assert::AreEqual(2ull, static_cast<unsigned long long>(state.Total()));
		}

		TEST_METHOD(TheGateFallsBackOnEveryCauseUntilRebound)
		{
			MotionValidity::State state;
			MotionValidity::ConsumerGate gate;
			Assert::IsFalse(gate.Bound());
			Assert::IsFalse(gate.Usable(state, 1, 2), L"nothing bound: fallback");
			for (Cause cause : kAllCauses)
			{
				gate.Bind(state, 20, 21);
				Assert::IsTrue(gate.Check(state, 20, 21));
				Assert::IsTrue(gate.UsableFrom(state, 20));
				Assert::IsTrue(gate.UsableAt(state, 21));
				Assert::IsFalse(gate.Usable(state, 21, 22), L"another pair");
				Assert::IsFalse(gate.UsableAt(state, 20));
				state.Invalidate(cause);
				Assert::IsFalse(gate.Check(state, 20, 21), L"stale after the cause");
				Assert::IsFalse(gate.CheckAt(state, 21));
			}
			Assert::AreEqual(static_cast<unsigned long long>(MotionValidity::kCauseCount),
				static_cast<unsigned long long>(gate.Uses()));
			Assert::AreEqual(static_cast<unsigned long long>(2 * MotionValidity::kCauseCount),
				static_cast<unsigned long long>(gate.Fallbacks()));
			// Bound to an epoch captured before the invalidation (inputs taken earlier).
			const uint64_t taken = state.Epoch();
			state.Invalidate(Cause::Gap);
			gate.Bind(30, 31, taken);
			Assert::IsFalse(gate.Usable(state, 30, 31), L"made from inputs taken before the gap");
			gate.Clear();
			Assert::IsFalse(gate.Bound());
		}

		TEST_METHOD(DescribeStringsAreDistinctAndNamed)
		{
			std::vector<std::string> names, phrases;
			for (Cause cause : kAllCauses)
			{
				const std::string name = MotionValidity::Name(cause);
				const std::string phrase = MotionValidity::Describe(cause);
				Assert::IsFalse(name.empty());
				Assert::IsFalse(phrase.empty());
				Assert::AreNotEqual(std::string("unknown"), name);
				Assert::AreNotEqual(std::string("unknown cause"), phrase);
				for (const auto& n : names) Assert::AreNotEqual(n, name);
				for (const auto& p : phrases) Assert::AreNotEqual(p, phrase);
				names.push_back(name);
				phrases.push_back(phrase);
			}
			Assert::AreEqual(std::string("resync or source change"), std::string(MotionValidity::Describe(Cause::Resync)));
			Assert::AreEqual(std::string("frame gap"), std::string(MotionValidity::Describe(Cause::Gap)));
			Assert::AreEqual(std::string("live queue reset"), std::string(MotionValidity::Describe(Cause::QueueReset)));
			Assert::AreEqual(std::string("drift_drop"), std::string(MotionValidity::Name(Cause::DriftDrop)));
			Assert::AreEqual(std::string("unknown"), std::string(MotionValidity::Name(static_cast<Cause>(99))));
			Assert::AreEqual(std::string("contiguous"), std::string(MotionValidity::Describe(Continuity::Contiguous)));
			MotionValidity::State state;
			const uint64_t e = state.Epoch();
			Assert::AreEqual(e, state.Invalidate(static_cast<Cause>(99)), L"an unknown cause is ignored");
			Assert::AreEqual(0ull, static_cast<unsigned long long>(state.Total()));
		}

		// Invalidations from "capture" and "UI" threads while a "render" thread keeps a
		// run and checks pairs and a "producer" thread checks stored pairs: no torn
		// state, every invalidation counted, and no pair taken before an invalidation
		// is ever valid after it.
		TEST_METHOD(ConcurrentInvalidateAndCheckStress)
		{
			MotionValidity::State state;
			std::atomic<bool> stop{ false };
			std::atomic<unsigned long long> staleAccepted{ 0 }, checks{ 0 };
			constexpr int kInvalidationsPerThread = 2000;

			auto invalidator = [&](Cause a, Cause b)
			{
				for (int i = 0; i < kInvalidationsPerThread; ++i)
				{
					state.Invalidate((i & 1) ? a : b);
					if ((i & 63) == 0) std::this_thread::yield();
				}
			};
			struct StressThreadsStopJoinGuard
			{
				std::atomic<bool>& stopFlag;
				std::thread render;
				std::thread producer;
				std::thread capture;
				std::thread ui;
				void Finish()
				{
					if (capture.joinable()) capture.join();
					if (ui.joinable()) ui.join();
					stopFlag.store(true, std::memory_order_release);
					if (render.joinable()) render.join();
					if (producer.joinable()) producer.join();
				}
				~StressThreadsStopJoinGuard()
				{
					stopFlag.store(true, std::memory_order_release);
					if (capture.joinable()) capture.join();
					if (ui.joinable()) ui.join();
					if (render.joinable()) render.join();
					if (producer.joinable()) producer.join();
				}
			} threads{ stop };
			threads.render = std::thread([&]
			{
				uint64_t sequence = 1;
				uint64_t seen = state.Epoch();
				uint64_t older = state.Epoch();   // the epoch a pair was taken in, some iterations ago
				while (!stop.load(std::memory_order_acquire))
				{
					state.NoteKept(sequence);
					const uint64_t now = state.Epoch();
					// The epoch only moves forward: once it has been seen past `older`, a pair
					// taken in `older` must never be valid again.
					if (now != older && state.PairValid(sequence, sequence + 1, older, older)) staleAccepted.fetch_add(1);
					if ((sequence & 15) == 0) older = now;
					state.Consume(seen);
					++sequence;
					checks.fetch_add(1, std::memory_order_relaxed);
					std::this_thread::yield();
				}
			});
			threads.producer = std::thread([&]
			{
				MotionValidity::ConsumerGate gate;
				uint64_t from = 1000000;
				while (!stop.load(std::memory_order_acquire))
				{
					const uint64_t made = state.Epoch();
					gate.Bind(from, from + 1, made);
					// Once the epoch has moved on, the binding must never be usable again.
					if (state.Epoch() != made && gate.Usable(state, from, from + 1)) staleAccepted.fetch_add(1);
					++from;
					checks.fetch_add(1, std::memory_order_relaxed);
					std::this_thread::yield();
				}
			});
			threads.capture = std::thread(invalidator, Cause::Gap, Cause::DriftDrop);
			threads.ui = std::thread(invalidator, Cause::Resync, Cause::QueueReset);
			threads.Finish();

			Assert::AreEqual(0ull, staleAccepted.load());
			Assert::IsTrue(checks.load() > 0);
			const uint64_t explicitCount = static_cast<uint64_t>(4) * (kInvalidationsPerThread / 2);
			Assert::AreEqual(static_cast<unsigned long long>(kInvalidationsPerThread / 2),
				static_cast<unsigned long long>(state.Count(Cause::DriftDrop)));
			Assert::AreEqual(static_cast<unsigned long long>(kInvalidationsPerThread / 2),
				static_cast<unsigned long long>(state.Count(Cause::Resync)));
			Assert::AreEqual(static_cast<unsigned long long>(kInvalidationsPerThread / 2),
				static_cast<unsigned long long>(state.Count(Cause::QueueReset)));
			// Gap: the capture thread's plus any the render thread's NoteKept found (none:
			// its sequence is always contiguous), so exactly the explicit ones.
			Assert::AreEqual(static_cast<unsigned long long>(kInvalidationsPerThread / 2),
				static_cast<unsigned long long>(state.Count(Cause::Gap)));
			Assert::AreEqual(static_cast<unsigned long long>(explicitCount), static_cast<unsigned long long>(state.Total()));
			Assert::AreEqual(kInitial + explicitCount, state.Epoch(),
				L"every invalidation moved the epoch exactly once");
		}

		// RA1-M3: PairEpochCurrent(0) fails closed and increments EpochUnstamped() on every call;
		// a stamped current epoch (negative control) returns true without incrementing EpochUnstamped().
		BEGIN_TEST_METHOD_ATTRIBUTE(PairEpochCurrentRefusesUnstampedZeroAndCountsIt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PairEpochCurrentRefusesUnstampedZeroAndCountsIt)
		{
			MotionValidity::State state;
			Assert::AreEqual(0ull, static_cast<unsigned long long>(state.EpochUnstamped()),
				L"clean state starts with zero unstamped refusals");

			Assert::IsFalse(state.PairEpochCurrent(0), L"unstamped epoch 0 must fail closed");
			Assert::AreEqual(1ull, static_cast<unsigned long long>(state.EpochUnstamped()),
				L"first unstamped check increments EpochUnstamped");
			Assert::IsFalse(state.PairEpochCurrent(0), L"repeated unstamped epoch 0 fails closed");
			Assert::AreEqual(2ull, static_cast<unsigned long long>(state.EpochUnstamped()),
				L"second unstamped check increments EpochUnstamped again");

			// Negative control: current stamped epoch succeeds and leaves EpochUnstamped unchanged.
			const uint64_t current = state.Epoch();
			Assert::IsTrue(current != 0, L"current epoch is non-zero");
			Assert::IsTrue(state.PairEpochCurrent(current), L"current stamped epoch is accepted");
			Assert::AreEqual(2ull, static_cast<unsigned long long>(state.EpochUnstamped()),
				L"negative control: stamped epoch leaves EpochUnstamped unchanged");

			// Gap invalidation keeps pre-gap stamped pairs valid, while unstamped 0 still fails closed.
			state.Invalidate(Cause::Gap);
			Assert::IsTrue(state.PairEpochCurrent(current), L"pre-gap stamped epoch remains valid across Gap");
			Assert::AreEqual(2ull, static_cast<unsigned long long>(state.EpochUnstamped()));
			Assert::IsFalse(state.PairEpochCurrent(0), L"unstamped 0 still fails closed after Gap");
			Assert::AreEqual(3ull, static_cast<unsigned long long>(state.EpochUnstamped()));

			// Non-Gap invalidation refuses an older non-zero epoch without incrementing EpochUnstamped.
			state.Invalidate(Cause::SettingsChange);
			Assert::IsFalse(state.PairEpochCurrent(current), L"older non-zero epoch is refused after SettingsChange");
			Assert::AreEqual(3ull, static_cast<unsigned long long>(state.EpochUnstamped()),
				L"stale non-zero epoch refusal must not be miscounted as unstamped");
			Assert::IsTrue(state.PairEpochCurrent(state.Epoch()), L"new current epoch is accepted");
			Assert::AreEqual(3ull, static_cast<unsigned long long>(state.EpochUnstamped()));
		}
	};
}
