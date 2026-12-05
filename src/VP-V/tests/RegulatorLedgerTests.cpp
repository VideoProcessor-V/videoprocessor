// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// CF-C job REGULATOR (owner 2026-12-05 10:18: keep the regulator ACTIVE and monitor it: every action visible, a reviewable
// ledger and a summary counter). Red tests of the pinned contract (p3-audit\cf-c-spec.md, "Job REGULATOR") on
// src/VP-V/core/Regulator.h:
//   RegCounts { shed, restored, levelDown, levelUp, other } and Regulator::Counts() (every action since Configure),
//   RegActionName(RegAction), Regulator::TraceTotal(), Regulator::TracesSince(cursor, out, max, lost),
//   RegLedgerLine(const RegTrace&), Regulator::SummaryLine().
// The new names are reached through SFINAE probes so this file compiles on the base, where each test fails on the
// missing member with a message naming it. Expected values are derived from the regulator's own traces (Traces(), which
// exists on the base), never fixed counts. CPU only, deterministic rigs as in SkeletonRegulatorTests.cpp.

#include <VP-V/core/Regulator.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace RegulatorLedgerTestsNs
{
	using namespace VpSkeleton;

	const double kPeriod = 1000.0 / 60.0;

	// ---- the pinned contract, as the test reads it ----------------------------------------------------------------------

	// RegActionName, enum order (spec, pinned).
	const char* const kActionNames[] = { "none", "back-off", "grow", "moved into the render", "moved back to the lane", "dropped",
		"restored", "forced live", "conservative floor", "step-down at a cut", "step-down at a minor change",
		"skipped to the next frame", "pinned at minimum" };
	const size_t kActionCount = sizeof(kActionNames) / sizeof(kActionNames[0]);

	struct Tally
	{
		bool present = false;
		uint64_t shed = 0, restored = 0, levelDown = 0, levelUp = 0, other = 0;
	};

	// The spec's classification: shed = MoveToRender, Drop, ForcedLive; restored = MoveToLane, Restore; levelDown = BackOff,
	// StepDownCut, StepDownMinor, ConservativeFloor; levelUp = Grow; other = SkipToNext, PinnedMin.
	void Classify(RegAction a, Tally& t)
	{
		switch (a) {
		case RegAction::MoveToRender:
		case RegAction::Drop:
		case RegAction::ForcedLive: ++t.shed; break;
		case RegAction::MoveToLane:
		case RegAction::Restore: ++t.restored; break;
		case RegAction::BackOff:
		case RegAction::StepDownCut:
		case RegAction::StepDownMinor:
		case RegAction::ConservativeFloor: ++t.levelDown; break;
		case RegAction::Grow: ++t.levelUp; break;
		case RegAction::SkipToNext:
		case RegAction::PinnedMin: ++t.other; break;
		default: Assert::Fail(L"a trace recorded RegAction::None"); break;
		}
	}

	std::string Fixed2(double v)
	{
		char b[64];
		std::snprintf(b, sizeof(b), "%.2f", v);
		return b;
	}

	// "Regulator ledger: frame <seq> <RegActionName>[ product <id>] level <level> slack5 <x.xx> ms margin <y.yy> ms delta <z.zz> ms"
	std::string ExpectedLedger(const RegTrace& t)
	{
		std::string s = "Regulator ledger: frame " + std::to_string(t.seq) + " " + kActionNames[size_t(t.action)];
		if (t.id != kNoProduct)
			s += " product " + std::to_string(unsigned(t.id));
		s += " level " + std::to_string(unsigned(t.level));
		s += " slack5 " + Fixed2(double(t.slackLowMs)) + " ms margin " + Fixed2(double(t.marginMs)) + " ms delta "
			+ Fixed2(double(t.predictedDeltaMs)) + " ms";
		return s;
	}

	// "Regulator: active, no actions yet" | "Regulator: <shed> shed, <restored> restored, <levelDown> level down, <levelUp>
	// level up; last: <RegActionName> [product <id> ]at frame <seq>"
	std::string ExpectedSummary(const Tally& c, const RegTrace* last)
	{
		if (last == nullptr)
			return "Regulator: active, no actions yet";
		std::string s = "Regulator: " + std::to_string(c.shed) + " shed, " + std::to_string(c.restored) + " restored, "
			+ std::to_string(c.levelDown) + " level down, " + std::to_string(c.levelUp) + " level up; last: "
			+ kActionNames[size_t(last->action)] + " ";
		if (last->id != kNoProduct)
			s += "product " + std::to_string(unsigned(last->id)) + " ";
		return s + "at frame " + std::to_string(last->seq);
	}

	// ---- SFINAE probes: present after the blue change, absent (present == false) on the base ---------------------------

	struct Str
	{
		bool present = false;
		std::string s;
	};
	struct U64
	{
		bool present = false;
		uint64_t v = 0;
	};
	struct Since
	{
		bool present = false;
		uint64_t lost = 0;
		std::vector<RegTrace> t;
	};
	const uint64_t kLostUnwritten = 0xDEADBEEFDEADBEEFull;   // `lost` must be written on every call

	template <class R>
	auto ProbeCounts(const R& r, int) -> decltype(void(r.Counts().shed), void(r.Counts().restored), void(r.Counts().levelDown),
		void(r.Counts().levelUp), void(r.Counts().other), Tally())
	{
		const auto c = r.Counts();
		Tally t;
		t.present = true;
		t.shed = uint64_t(c.shed);
		t.restored = uint64_t(c.restored);
		t.levelDown = uint64_t(c.levelDown);
		t.levelUp = uint64_t(c.levelUp);
		t.other = uint64_t(c.other);
		return t;
	}
	template <class R>
	Tally ProbeCounts(const R&, long) { return Tally(); }

	template <class R>
	auto ProbeTotal(const R& r, int) -> decltype(void(uint64_t(r.TraceTotal())), U64())
	{
		U64 u;
		u.present = true;
		u.v = uint64_t(r.TraceTotal());
		return u;
	}
	template <class R>
	U64 ProbeTotal(const R&, long) { return U64(); }

	template <class R>
	auto ProbeSince(const R& r, uint64_t cursor, size_t max, int)
		-> decltype(void(size_t(r.TracesSince(cursor, static_cast<RegTrace*>(nullptr), max, std::declval<uint64_t&>()))), Since())
	{
		Since s;
		s.present = true;
		s.t.resize(max + 1);
		uint64_t lost = kLostUnwritten;
		const size_t n = size_t(r.TracesSince(cursor, s.t.data(), max, lost));
		Assert::IsTrue(n <= max, L"TracesSince wrote more than max");
		s.t.resize(n);
		s.lost = lost;
		return s;
	}
	template <class R>
	Since ProbeSince(const R&, uint64_t, size_t, long) { return Since(); }

	// Free functions: found by argument-dependent lookup in VpSkeleton (RegAction / RegTrace) when they exist.
	template <class A>
	auto ProbeName(A a, int) -> decltype(void(static_cast<const char*>(RegActionName(a))), Str())
	{
		Str s;
		const char* p = RegActionName(a);
		s.present = p != nullptr;
		s.s = p != nullptr ? p : "";
		return s;
	}
	template <class A>
	Str ProbeName(A, long) { return Str(); }

	template <class T>
	auto ProbeLedger(const T& t, int) -> decltype(void(std::string(RegLedgerLine(t))), Str())
	{
		Str s;
		s.present = true;
		s.s = RegLedgerLine(t);
		return s;
	}
	template <class T>
	Str ProbeLedger(const T&, long) { return Str(); }

	template <class R>
	auto ProbeSummary(const R& r, int) -> decltype(void(std::string(r.SummaryLine())), Str())
	{
		Str s;
		s.present = true;
		s.s = r.SummaryLine();
		return s;
	}
	template <class R>
	Str ProbeSummary(const R&, long) { return Str(); }

	Tally CountsOf(const Regulator& r)
	{
		const Tally t = ProbeCounts(r, 0);
		Assert::IsTrue(t.present, L"Regulator::Counts() returning RegCounts {shed, restored, levelDown, levelUp, other} is missing");
		return t;
	}
	uint64_t TotalOf(const Regulator& r)
	{
		const U64 u = ProbeTotal(r, 0);
		Assert::IsTrue(u.present, L"Regulator::TraceTotal() is missing");
		return u.v;
	}
	Since SinceOf(const Regulator& r, uint64_t cursor, size_t max)
	{
		const Since s = ProbeSince(r, cursor, max, 0);
		Assert::IsTrue(s.present, L"Regulator::TracesSince(cursor, out, max, lost) is missing");
		return s;
	}
	std::string SummaryOf(const Regulator& r)
	{
		const Str s = ProbeSummary(r, 0);
		Assert::IsTrue(s.present, L"Regulator::SummaryLine() is missing");
		return s.s;
	}
	std::string LedgerOf(const RegTrace& t)
	{
		const Str s = ProbeLedger(t, 0);
		Assert::IsTrue(s.present, L"RegLedgerLine(const RegTrace&) is missing");
		return s.s;
	}

	// ---- rigs (as SkeletonRegulatorTests.cpp) ---------------------------------------------------------------------------

	ProductId F(int i)
	{
		const ProductId fill[5] = { kP5MonitorTiles, kP6EntranceAhead, kP9CameraSmoothed, kP10cGrainSplitChroma, kP12LightLevel };
		return fill[i];
	}

	RegProduct P(ProductId id, Tier tier, bool identical, bool reduced, double cost)
	{
		RegProduct p;
		p.id = id;
		p.tier = tier;
		p.identical = identical;
		p.reducedMode = reduced;
		p.inRenderMs = cost;
		return p;
	}

	// Ladder (non-deterministic): T0 F0, F1; T1 F2, F4; T2 F3 = 5 steps. F1 has no reduced mode (forced live when it cannot
	// move); F3 and F4 are not identical (dropped when shed); F2 is identical and fits the calm budget (moved).
	std::vector<RegProduct> Products()
	{
		std::vector<RegProduct> v;
		v.push_back(P(F(0), Tier::T0, true, true, 2.0));
		v.push_back(P(F(1), Tier::T0, true, false, 3.0));
		v.push_back(P(F(2), Tier::T1, true, true, 4.0));
		v.push_back(P(F(3), Tier::T2, false, true, 5.0));
		v.push_back(P(F(4), Tier::T1, false, true, 0.0));
		return v;
	}

	void Feed(Regulator& r, uint64_t& seq, double slack, double render)
	{
		for (size_t i = 0; i < r.WindowFrames(); ++i)
			r.OnFrame(seq++, slack, render, false);
	}

	std::vector<RegTrace> AllTraces(const Regulator& r)
	{
		std::vector<RegTrace> t(Regulator::kTraceCapacity);
		t.resize(r.Traces(t.data(), t.size()));
		return t;
	}

	Tally TallyOf(const std::vector<RegTrace>& traces)
	{
		Tally t;
		t.present = true;
		for (const RegTrace& x : traces)
			Classify(x.action, t);
		return t;
	}

	bool Saw(const std::vector<RegTrace>& traces, RegAction a)
	{
		for (const RegTrace& x : traces)
			if (x.action == a)
				return true;
		return false;
	}

	// Overload with a late T1 product, recovery, three cuts (drop, drop, move into the render), a MINOR change (move), a FULL
	// floor, recovery again: every RegAction except None, and fewer actions than the ring holds (checked by the caller).
	void RunEveryAction(Regulator& r, uint64_t& seq)
	{
		using namespace VpIndicator;
		for (int w = 0; w < 4; ++w) {
			r.OnLaneLate(F(2), 3);
			Feed(r, seq, 0.0, 5.0);
		}
		for (int w = 0; w < 40 && r.Level() < r.MaxLevel(); ++w)
			Feed(r, seq, 8.0, 5.0);
		Assert::AreEqual(r.MaxLevel(), r.Level(), L"rig: recovered to the top before the cuts");
		for (int k = 0; k < 3; ++k) {
			r.OnCut();
			Feed(r, seq, 8.0, 5.0);
		}
		r.OnIndicatorChange(Bit(kContinuity));
		Feed(r, seq, 8.0, 5.0);
		r.OnIndicatorChange(Bit(kFull));
		for (int w = 0; w < 40 && r.Level() < r.MaxLevel(); ++w)
			Feed(r, seq, 8.0, 5.0);
		Assert::AreEqual(r.MaxLevel(), r.Level(), L"rig: recovered to the top at the end");
	}

	void AreEqualTally(const Tally& want, const Tally& got)
	{
		Assert::AreEqual(want.shed, got.shed, L"Counts().shed != shed actions in the traces");
		Assert::AreEqual(want.restored, got.restored, L"Counts().restored != restored actions in the traces");
		Assert::AreEqual(want.levelDown, got.levelDown, L"Counts().levelDown != level-down actions in the traces");
		Assert::AreEqual(want.levelUp, got.levelUp, L"Counts().levelUp != level-up actions in the traces");
		Assert::AreEqual(want.other, got.other, L"Counts().other != other actions in the traces");
	}

	// Empty ladder: every OnIndicatorChange(FULL) is exactly one ConservativeFloor trace at the last OnFrame's seq, and a
	// calm OnFrame never acts (no step to grow to). Records `n` such actions with seq 0 .. n - 1, checked against Traces()
	// while the ring has not wrapped.
	void RecordFloors(Regulator& r, uint64_t n)
	{
		using namespace VpIndicator;
		for (uint64_t i = 0; i < n; ++i) {
			r.OnFrame(i, 10.0, 1.0, false);
			r.OnIndicatorChange(Bit(kFull));
			if (i < Regulator::kTraceCapacity) {
				const std::vector<RegTrace> t = AllTraces(r);
				Assert::AreEqual(size_t(i + 1), t.size(), L"rig: one action per FULL change on the empty ladder");
				Assert::IsTrue(t.back().action == RegAction::ConservativeFloor && t.back().seq == i, L"rig: the floor at seq i");
			}
		}
	}

	TEST_CLASS(RegulatorLedgerTests)
	{
	public:
		// Counts() equals the tally of the traces by the spec's classification, through overload (back-off, drops, forced
		// live, pinned, late skips), recovery (grow, restores), cuts, a MINOR change and a FULL floor.
		TEST_METHOD(CountsEqualTheTallyOfTheTracesThroughOverloadAndRecovery)
		{
			Regulator r;
			r.Configure(Products(), kPeriod, false);
			uint64_t seq = 0;
			RunEveryAction(r, seq);
			const std::vector<RegTrace> tr = AllTraces(r);
			Assert::IsTrue(tr.size() < Regulator::kTraceCapacity, L"rig: the ring has not wrapped, Traces() holds every action");
			const RegAction every[] = { RegAction::BackOff, RegAction::Grow, RegAction::MoveToRender, RegAction::MoveToLane,
				RegAction::Drop, RegAction::Restore, RegAction::ForcedLive, RegAction::ConservativeFloor, RegAction::StepDownCut,
				RegAction::StepDownMinor, RegAction::SkipToNext, RegAction::PinnedMin };
			for (RegAction a : every)
				Assert::IsTrue(Saw(tr, a), (L"rig did not exercise action " + std::to_wstring(unsigned(a))).c_str());

			const Tally want = TallyOf(tr);
			AreEqualTally(want, CountsOf(r));
			Assert::AreEqual(uint64_t(tr.size()), TotalOf(r), L"TraceTotal() != the actions recorded");
		}

		// The counts and the total are never limited by the 256-entry ring; Configure resets them.
		TEST_METHOD(CountsAndTotalOutliveTheRingAndConfigureResetsThem)
		{
			Regulator r;
			r.Configure(std::vector<RegProduct>(), kPeriod, false);
			const uint64_t n = Regulator::kTraceCapacity + Regulator::kTraceCapacity / 2 + 3;
			RecordFloors(r, n);
			Assert::AreEqual(n, TotalOf(r), L"TraceTotal() counts every action, not the ring");
			const Tally c = CountsOf(r);
			Assert::AreEqual(n, c.levelDown, L"every FULL floor is a level-down action, beyond the ring");
			Assert::AreEqual(uint64_t(0), c.shed + c.restored + c.levelUp + c.other, L"nothing else happened");

			// A second Configure starts a new run.
			r.Configure(Products(), kPeriod, false);
			Assert::AreEqual(size_t(0), AllTraces(r).size(), L"rig: Configure clears the traces");
			Assert::AreEqual(uint64_t(0), TotalOf(r), L"Configure resets TraceTotal()");
			const Tally z = CountsOf(r);
			Assert::AreEqual(uint64_t(0), z.shed + z.restored + z.levelDown + z.levelUp + z.other, L"Configure resets Counts()");
			const Since s = SinceOf(r, 0, Regulator::kTraceCapacity);
			Assert::AreEqual(size_t(0), s.t.size(), L"nothing since Configure");
			Assert::AreEqual(uint64_t(0), s.lost, L"nothing lost since Configure");
		}

		// TracesSince: cursor 0 after more than 256 actions -> the ring oldest first and lost == total - 256; a cursor inside
		// the overwritten part loses only what follows it; cursor == total -> nothing; a recent cursor -> just the newest.
		TEST_METHOD(TracesSinceReportsOverflowOldestFirst)
		{
			Regulator r;
			r.Configure(std::vector<RegProduct>(), kPeriod, false);
			const uint64_t cap = Regulator::kTraceCapacity;
			const uint64_t n = cap + cap / 2 + 3;
			RecordFloors(r, n);
			const std::vector<RegTrace> ring = AllTraces(r);
			Assert::AreEqual(size_t(cap), ring.size(), L"rig: the ring is full");

			const Since all = SinceOf(r, 0, size_t(n));
			Assert::AreEqual(size_t(cap), all.t.size(), L"cursor 0: every action still in the ring");
			Assert::AreEqual(n - cap, all.lost, L"cursor 0: lost == total - capacity");
			for (size_t k = 0; k < all.t.size(); ++k) {
				Assert::AreEqual(n - cap + k, all.t[k].seq, L"oldest first, consecutive");
				Assert::AreEqual(ring[k].seq, all.t[k].seq, L"the same entries as Traces()");
				Assert::IsTrue(ring[k].action == all.t[k].action, L"the same actions as Traces()");
			}

			const uint64_t inLost = 10;
			const Since mid = SinceOf(r, inLost, size_t(n));
			Assert::AreEqual(size_t(cap), mid.t.size(), L"a cursor in the overwritten part: the whole ring");
			Assert::AreEqual(n - cap - inLost, mid.lost, L"only the actions after the cursor count as lost");

			const Since none = SinceOf(r, n, size_t(n));
			Assert::AreEqual(size_t(0), none.t.size(), L"cursor == total: nothing new");
			Assert::AreEqual(uint64_t(0), none.lost, L"cursor == total: nothing lost");

			const uint64_t recent = 5;
			const Since tail = SinceOf(r, n - recent, size_t(n));
			Assert::AreEqual(size_t(recent), tail.t.size(), L"a recent cursor: just the newest actions");
			Assert::AreEqual(uint64_t(0), tail.lost, L"a recent cursor: nothing lost");
			for (size_t k = 0; k < tail.t.size(); ++k)
				Assert::AreEqual(n - recent + k, tail.t[k].seq, L"newest actions, oldest first");
		}

		// RegActionName names every action in enum order.
		TEST_METHOD(RegActionNameNamesEveryActionInEnumOrder)
		{
			Assert::AreEqual(size_t(RegAction::PinnedMin) + 1, kActionCount, L"one name per RegAction");
			for (size_t i = 0; i < kActionCount; ++i) {
				const Str s = ProbeName(RegAction(i), 0);
				Assert::IsTrue(s.present, L"RegActionName(RegAction) is missing or returned null");
				Assert::AreEqual(std::string(kActionNames[i]), s.s, (L"RegActionName of action " + std::to_wstring(i)).c_str());
			}
		}

		// RegLedgerLine: fixed traces (product / no product, negative values) and every trace of a full rig.
		TEST_METHOD(RegLedgerLineFormatsProductAndNoProductTraces)
		{
			RegTrace moved;
			moved.seq = 1234;
			moved.action = RegAction::MoveToRender;
			moved.id = kP5MonitorTiles;
			moved.level = 3;
			moved.slackLowMs = 4.5f;
			moved.marginMs = 0.25f;
			moved.predictedDeltaMs = 2.0f;
			Assert::AreEqual("Regulator ledger: frame 1234 moved into the render product " + std::to_string(unsigned(kP5MonitorTiles))
					+ " level 3 slack5 4.50 ms margin 0.25 ms delta 2.00 ms",
				LedgerOf(moved), L"product action");

			RegTrace back;
			back.seq = 77;
			back.action = RegAction::BackOff;
			back.id = kNoProduct;
			back.level = 1;
			back.slackLowMs = -1.25f;
			back.marginMs = 0.5f;
			back.predictedDeltaMs = 0.f;
			const std::string b = LedgerOf(back);
			Assert::AreEqual(std::string("Regulator ledger: frame 77 back-off level 1 slack5 -1.25 ms margin 0.50 ms delta 0.00 ms"), b,
				L"level action");
			Assert::IsTrue(b.find("product") == std::string::npos, L"no product named for kNoProduct");

			RegTrace lane = moved;
			lane.action = RegAction::MoveToLane;
			lane.predictedDeltaMs = -3.0f;
			Assert::AreEqual("Regulator ledger: frame 1234 moved back to the lane product " + std::to_string(unsigned(kP5MonitorTiles))
					+ " level 3 slack5 4.50 ms margin 0.25 ms delta -3.00 ms",
				LedgerOf(lane), L"negative delta");

			Regulator r;
			r.Configure(Products(), kPeriod, false);
			uint64_t seq = 0;
			RunEveryAction(r, seq);
			for (const RegTrace& t : AllTraces(r))
				Assert::AreEqual(ExpectedLedger(t), LedgerOf(t), L"a rig trace");
		}

		// SummaryLine: "no actions yet" before any action; afterwards the counts and the last action (with / without product).
		TEST_METHOD(SummaryLineBeforeAndAfterActions)
		{
			using namespace VpIndicator;
			Regulator r;
			r.Configure(Products(), kPeriod, false);
			Assert::AreEqual(size_t(0), AllTraces(r).size(), L"rig: no action at Configure");
			Assert::AreEqual(ExpectedSummary(Tally(), nullptr), SummaryOf(r), L"before any action");

			uint64_t seq = 0;
			Feed(r, seq, 0.0, 5.0);   // one bad window: a back-off and the shed products
			std::vector<RegTrace> tr = AllTraces(r);
			Assert::IsTrue(!tr.empty() && tr.back().id != kNoProduct, L"rig: the last action names a product");
			const std::string withProduct = SummaryOf(r);
			Assert::AreEqual(ExpectedSummary(TallyOf(tr), &tr.back()), withProduct, L"after a product action");

			r.OnIndicatorChange(Bit(kFull));   // at the T0 floor already: a floor action without a product
			tr = AllTraces(r);
			Assert::IsTrue(tr.back().action == RegAction::ConservativeFloor && tr.back().id == kNoProduct,
				L"rig: the last action is a floor without product");
			const std::string noProduct = SummaryOf(r);
			Assert::AreEqual(ExpectedSummary(TallyOf(tr), &tr.back()), noProduct, L"after a level action");
			Assert::IsTrue(noProduct != withProduct, L"the summary follows the actions");

			r.Configure(Products(), kPeriod, false);
			Assert::AreEqual(ExpectedSummary(Tally(), nullptr), SummaryOf(r), L"Configure resets the summary");
		}
	};
}
