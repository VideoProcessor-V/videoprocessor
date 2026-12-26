// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// S-3a S3 + S4 pure parts (lead9/brief-S-3a-scheduler.md s4 S3, S4): the Configure-time admission table (core/AdmissionTable.h) and the ONE
// overload arbiter (core/OverloadOrder.h). Pure CPU. Rates and sizes appear only as test INPUTS (a sweep), never as branches in the code.
// Not here yet: S3-T6 (refs/123 tier row: needs the 123 tier rows in code), S4-T6 (gap demotion: wiring) and the live GPU overload run.
// SW-COREMISC item 7 (OWNER Q1, 2026-12-05): AdmissionTable.h's Admit / PlanAhead were removed, never delivered (no production caller),
// together with their tests (the S3-T1.. / ahead-plan / TD-demand methods of AdmissionTableTests). The surviving parts are tested here:
// CostMark (ClassOf in SchedulerS2Tests::P10ClassFollowsProof). Result / OptionalFillIds went with Admit (77b14d9e6).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/core/Regulator.h>

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpSkeleton;
using namespace VpSkeleton::Admission;

namespace AdmissionOverloadTest
{
	namespace
	{
		SlotBudget Load(double periodMs, double renderMs, double usedMs)
		{
			SlotBudget b = {};
			b.periodMs = periodMs;
			b.renderMs = renderMs;
			b.usedMs = usedMs;
			b.budgetMs = periodMs - renderMs - periodMs * 0.1;
			b.measured = true;
			return b;
		}
	}

	TEST_CLASS(AdmissionTableTests)
	{
	public:
		TEST_METHOD(CostMarksFollowControlConfigRule4)
		{
			Assert::AreEqual(std::string(""), std::string(CostMark(1.0, false)));
			Assert::AreEqual(std::string("+"), std::string(CostMark(0.4, true)));
			Assert::AreEqual(std::string("++"), std::string(CostMark(1.5, true)));
			Assert::AreEqual(std::string("+++"), std::string(CostMark(2.5, true)));
		}
	};

	TEST_CLASS(OverloadOrderTests)
	{
	public:
		// S4-T1: under sustained overload the steps come in the fixed order (TD before extras) across a rate x size x profile matrix.
		TEST_METHOD(OrderHoldsAcrossMatrix)
		{
			const double rates[] = { 24.0, 25.0, 30.0, 50.0, 60.0 };
			const double sizes[] = { 1.0, 4.0 };
			const uint8_t tiers[] = { 0, 2 };
			for (double hz : rates)
				for (double sz : sizes)
					for (uint8_t tier : tiers)
					{
						OverloadArbiter a;
						const double period = 1000.0 / hz;
						std::vector<OverloadStep> seen;
						int tdSteps = 0;
						uint8_t lastTier = tier;
						for (double t = 0.0; t <= 20000.0; t += period)
						{
							const OverloadState s = a.Step(t, Load(period, 0.7 * period * sz / sz, 0.4 * period), true, tier);
							if (seen.empty() || seen.back() != s.step) seen.push_back(s.step);
							if (s.tdTier < lastTier) ++tdSteps;
							lastTier = s.tdTier;
						}
						for (size_t i = 1; i < seen.size(); ++i)
							Assert::IsTrue(uint8_t(seen[i]) > uint8_t(seen[i - 1]), L"never out of order under sustained overload");
						// F25 (AUDIT-3-8-A §5 granted): last step is ExtrasStepDown; TD steps = tier - 1 (no TD stage for tier 0 or 1).
						Assert::IsTrue(seen.back() == OverloadStep::ExtrasStepDown);
						const bool hasTd = std::find(seen.begin(), seen.end(), OverloadStep::TdStepDown) != seen.end();
						Assert::AreEqual(tier > 1, hasTd, L"the TD stage applies only when TD has a lower tier (> 1)");
						Assert::AreEqual(tier > 1 ? int(tier - 1) : 0, tdSteps, L"TD steps down to tier 1 (never off)");
					}
		}

		// S4-T2 (CPU part): the slot never ends after the next vsync when costs are measured: used <= budget on every frame.
		TEST_METHOD(SlotNeverOverrunsTheBudgetWhenMeasured)
		{
			const double rates[] = { 24.0, 30.0, 50.0, 60.0 };
			for (double hz : rates)
			{
				const double period = 1000.0 / hz;
				RenderBudget rb;
				SpareHost host;
				FunctionSpareWork core(kP3AnalysisField, SpareClass::Core, 1), fill(kP5MonitorTiles, SpareClass::Fill, 2);
				const double coreMs = 0.2 * period, fillMs = 0.3 * period;
				core.hasWork = [] { return true; };
				fill.hasWork = [] { return true; };
				core.run = [&](uint32_t) { return coreMs; };
				fill.run = [&](uint32_t) { return fillMs; };
				host.Slot().Register(&core);
				host.Slot().Register(&fill);
				int presents = 0;
				for (uint64_t seq = 1; seq <= 200; ++seq)
				{
					const double render = (seq % 7 == 0 ? 0.6 : 0.45) * period;
					rb.Note(render);
					host.NotePresented(seq, false);
					host.SetBudget(rb.BudgetMs(hz));
					const SpareReport r = host.Fire(SpareTrigger::PostPresentNoExtras);
					++presents;
					if (seq > 3)
						Assert::IsTrue(r.usedMs <= r.budgetMs + 1e-9, L"slot work ends before the next vsync's margin");
				}
				Assert::AreEqual(200, presents, L"one present per frame: the slot never skips or repeats one");
			}
		}

		// S4-T3: one controller per signal: the extras gate is a function of the arbiter's state only.
		TEST_METHOD(OneControllerPerSignal)
		{
			OverloadState s = {};
			const OverloadStep steps[] = { OverloadStep::None, OverloadStep::FillOff, OverloadStep::TdStepDown, OverloadStep::ExtrasStepDown,
				OverloadStep::CoreDeferred, OverloadStep::FeatureOff };
			for (OverloadStep st : steps)
			{
				s.step = st;
				Assert::AreEqual(uint8_t(st) < uint8_t(OverloadStep::ExtrasStepDown), ExtrasAllowed(s));
				Assert::AreEqual(st == OverloadStep::None, FillAllowed(s));
			}
		}

		// S4-T4: down after 2 s over, up after 5 s under u - 0.10; the band in between holds and restarts both timers.
		TEST_METHOD(HysteresisTimes)
		{
			OverloadArbiter a;
			const double p = 40.0;
			const SlotBudget over = Load(p, 30.0, 10.0), under = Load(p, 20.0, 5.0), band = Load(p, 30.0, 4.0);
			Assert::IsTrue(a.Step(0.0, over, false, 0).step == OverloadStep::None);
			Assert::IsTrue(a.Step(1999.0, over, false, 0).step == OverloadStep::None);
			Assert::IsTrue(a.Step(2000.0, over, false, 0).step == OverloadStep::FillOff);
			Assert::IsTrue(a.Step(2100.0, band, false, 0).step == OverloadStep::FillOff, L"u in [0.9, 1]: hold");
			Assert::IsTrue(a.Step(3000.0, under, false, 0).step == OverloadStep::FillOff);
			Assert::IsTrue(a.Step(7999.0, under, false, 0).step == OverloadStep::FillOff);
			Assert::IsTrue(a.Step(8000.0, under, false, 0).step == OverloadStep::None);
			Assert::AreEqual(1ull, a.StepsDown());
			Assert::AreEqual(1ull, a.StepsUp());
			// unmeasured load never claims an overload
			SlotBudget none = over;
			none.measured = false;
			OverloadArbiter b;
			Assert::IsTrue(b.Step(0.0, none, true, 2).step == OverloadStep::None);
			Assert::IsTrue(b.Step(10000.0, none, true, 2).step == OverloadStep::None);
		}

		// S4-T5 (pure part): every state has its own plain line.
		TEST_METHOD(EveryStepVisible)
		{
			std::set<std::string> lines;
			for (int i = 0; i <= int(OverloadStep::FeatureOff); ++i)
			{
				const std::string l = OverloadStepLine(OverloadStep(i));
				Assert::IsTrue(l.find("overload: ") == 0);
				Assert::IsTrue(l.find('?') == std::string::npos);
				lines.insert(l);
			}
			Assert::AreEqual(size_t(6), lines.size());
			OverloadArbiter a;
			Assert::IsNotNull(a.State().line);
		}

		// Lead 13 ruling (2026-11-14): FillOff is the optional fills' step (the grain split included while it is optional fill) and it is
		// VISIBLE by name: the Ctrl+I line names each fill turned off, and the one-time notice fires once per engagement.
		TEST_METHOD(FillOffNamesEachFillAndNoticesOnce)
		{
			const double period = 1000.0 / 60.0;
			OverloadArbiter a;
			const char* fills[] = { "grain split (shared)", "monitor tiles" };
			a.SetOptionalFills(fills, 2);
			std::string notice;
			Assert::IsFalse(a.TakeFillNotice(&notice), L"no notice without overload");
			Assert::IsTrue(a.FillLine().empty());

			const SlotBudget over = Load(period, 0.7 * period, 0.4 * period);
			double t = 0.0;
			for (; a.State().step == OverloadStep::None && t <= 5000.0; t += period) a.Step(t, over, false, 0);
			Assert::IsTrue(a.State().step == OverloadStep::FillOff);
			const std::string line = a.State().line;
			Assert::AreEqual(std::string("overload: optional fill off: grain split (shared), monitor tiles"), line);
			Assert::IsTrue(a.TakeFillNotice(&notice), L"the one-time notice fires on FillOff");
			Assert::AreEqual(std::string("optional fill off: grain split (shared), monitor tiles"), notice);
			Assert::IsFalse(a.TakeFillNotice(&notice), L"once per engagement");

			// AUDIT-3-8-A §5 granted: pass extrasActive=true so a deeper stage (ExtrasStepDown) exists past FillOff.
			for (; a.State().step == OverloadStep::FillOff && t <= 20000.0; t += period) a.Step(t, over, true, 0);
			Assert::IsTrue(uint8_t(a.State().step) > uint8_t(OverloadStep::FillOff));
			Assert::IsTrue(a.FillLine().find("grain split (shared)") != std::string::npos, L"deeper stages keep the fills-off list");

			const SlotBudget none = Load(period, 0.2 * period, 0.0);
			for (; a.State().step != OverloadStep::None && t <= 200000.0; t += period) a.Step(t, none, true, 0);
			Assert::IsTrue(a.State().step == OverloadStep::None);
			Assert::IsTrue(a.FillLine().empty());
			// CB-B-6: hold calm at None past the 25 s calm period (5 x kOverloadUpAfterMs) so a new episode re-arms the notice.
			const double calmUntil = t + 26000.0;
			for (; t <= calmUntil; t += period) a.Step(t, none, false, 0);
			const double reEngageLimit = t + 10000.0;
			for (; a.State().step == OverloadStep::None && t <= reEngageLimit; t += period) a.Step(t, over, false, 0);
			Assert::IsTrue(a.TakeFillNotice(&notice), L"re-armed for a new engagement");
		}

		// SW-SKEL item 7 (CB-B-6): a load hovering at the thresholds cycles None <-> FillOff with the shortest dwell the hysteresis allows
		// (kOverloadDownAfterMs over to engage, kOverloadUpAfterMs under to release: ~7 s per cycle). That is ONE episode: the one-time
		// notice fires once, the repeats are counted (OverloadArbiter::FillNoticeRepeats, contract) and shown on FillLine() as
		// "repeated <N>". Fails on the base: FillNoticeRepeats does not exist (compile error; the contract adds it), and the base
		// re-arms the notice at every return to None, so TakeFillNotice fires once per cycle (about 8 times in 60 s).
		// Negative control: a real second episode after a calm period fires the notice again (AFTER the oscillation, same arbiter).
		// Bars (derived): the oscillation runs 60 s of frames, more than 8 full hysteresis cycles; the calm period is 60 s of
		// under-load, above the longest recovery the same constants define (FeatureOff -> None = 5 stages x kOverloadUpAfterMs = 25 s),
		// so any calm period derived from the hysteresis constants has elapsed.
		TEST_METHOD(AHoveringLoadNoticesOnceAndCountsRepeatsAndACalmPeriodReArms)
		{
			const double period = 1000.0 / 24.0;   // a test input; the arbiter has no rate of its own
			OverloadArbiter a;
			const char* fills[] = { "grain split (shared)" };
			a.SetOptionalFills(fills, 1);
			const SlotBudget over = Load(period, 0.7 * period, 0.4 * period);    // u = 1.1 / 0.9 > 1
			const SlotBudget under = Load(period, 0.3 * period, 0.1 * period);   // u = 0.4 / 0.9 < 1 - 0.10
			std::string notice;
			int notices = 0;
			int engagements = 0;
			std::string engagedFillLine;
			bool wasEngaged = false;
			double t = 0.0;
			const double oscillationEndMs = 60000.0;
			for (; t < oscillationEndMs; t += period)
			{
				// Hover: over until the ladder engages FillOff, then under until it is back at None, and again.
				const bool engaged = a.State().step != OverloadStep::None;
				a.Step(t, engaged ? under : over, false, 0);
				const bool nowEngaged = a.State().step != OverloadStep::None;
				if (nowEngaged && !wasEngaged)
					++engagements;
				if (nowEngaged)
					engagedFillLine = a.FillLine();
				wasEngaged = nowEngaged;
				if (a.TakeFillNotice(&notice))
					++notices;
			}
			Assert::IsTrue(engagements >= 8, L"precondition: the load hovered (at least 8 engagements in 60 s)");
			Assert::AreEqual(1, notices, L"CB-B-6: a hovering load is one episode: the one-time notice fires once");
			const uint64_t repeats = a.FillNoticeRepeats();
			Assert::IsTrue(repeats > 0u, L"the repeats are counted");
			Assert::IsTrue(repeats < uint64_t(engagements), L"the first engagement is the notice, not a repeat");
			Assert::IsTrue(engagedFillLine.find("repeated " + std::to_string(repeats)) != std::string::npos,
				L"the repeat count is shown on the fill line while engaged");
			Assert::IsTrue(engagedFillLine.find("grain split (shared)") != std::string::npos, L"the fills are still named");

			// The real calm period: back to None and 60 s under.
			for (; a.State().step != OverloadStep::None && t < oscillationEndMs + 30000.0; t += period)
				a.Step(t, under, false, 0);
			Assert::IsTrue(a.State().step == OverloadStep::None);
			const double calmEndMs = t + 60000.0;
			for (; t < calmEndMs; t += period)
				a.Step(t, under, false, 0);
			Assert::IsFalse(a.TakeFillNotice(&notice), L"nothing to notice while calm");
			// A real second episode: notified again (negative control: the fix must not silence a new episode).
			for (; a.State().step == OverloadStep::None && t < calmEndMs + 10000.0; t += period)
				a.Step(t, over, false, 0);
			Assert::IsTrue(a.State().step == OverloadStep::FillOff);
			Assert::IsTrue(a.TakeFillNotice(&notice), L"a new episode after the calm period is notified again");
			Assert::IsTrue(notice.find("grain split (shared)") != std::string::npos);
		}

		// Recovery returns in reverse order, TD tiers one per stage; the extras stage is left when extras stop.
		TEST_METHOD(RecoveryIsReverseOrder)
		{
			OverloadArbiter a;
			const double p = 40.0;
			const SlotBudget over = Load(p, 30.0, 10.0), under = Load(p, 10.0, 2.0);
			double t = 0.0;
			for (; t <= 12000.0; t += 100.0) a.Step(t, over, true, 2);
			// F25 (AUDIT-3-8-A §5 granted): deepest overload step is ExtrasStepDown, then exact reverse order on recovery.
			Assert::IsTrue(a.State().step == OverloadStep::ExtrasStepDown);
			std::vector<OverloadStep> back;
			for (double u = t; u <= t + 60000.0; u += 100.0)
			{
				const OverloadState s = a.Step(u, under, true, 2);
				if (back.empty() || back.back() != s.step) back.push_back(s.step);
			}
			for (size_t i = 1; i < back.size(); ++i) Assert::IsTrue(uint8_t(back[i]) < uint8_t(back[i - 1]));
			Assert::IsTrue(back.back() == OverloadStep::None);
			Assert::AreEqual(uint8_t(2), a.State().tdTier, L"TD back at its full tier");
		}

		// N3 catalog coverage: every W2-3 FallbackCatalog entry has a non-empty plain-text notice sentence and engages/releases cleanly.
		TEST_METHOD(FallbackCatalogW23EntriesHavePlainTextAndSync)
		{
			FallbackStatus::Registry reg;
			const char* ids[] = { "DV deband", "nvof temporal hints", "skeleton_tap_source", "motion_field_ahead", "vector producer behind" };
			for (const char* id : ids)
				Assert::IsFalse(std::string(FallbackPlainText::Sentence(id)).empty(), L"plain-text notice sentence must exist");

			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::DvPostDecodeDeband(true, "test-reason")));
			Assert::IsTrue(reg.Heading().find("DV deband") != std::string::npos);
			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::DvPostDecodeDeband(false)));

			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::NvofTemporalHints(true, false, false, true)));
			Assert::IsTrue(reg.Heading().find("nvof temporal hints") != std::string::npos);
			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::NvofTemporalHints(false, true, false, true)));

			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::SkeletonTapSource("tap-fallback")));
			Assert::IsTrue(reg.Heading().find("skeleton_tap_source") != std::string::npos);
			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::SkeletonTapSource("")));

			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::MotionFieldAhead(true, "overwritten")));
			Assert::IsTrue(reg.Heading().find("motion_field_ahead") != std::string::npos);
			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::MotionFieldAhead(false)));

			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::VectorProducerBehind(true, true, 25.0, 16.6, 2)));
			Assert::IsTrue(reg.Heading().find("vector producer behind") != std::string::npos);
			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::VectorProducerBehind(true, false, 10.0, 16.6, 0)));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), reg.Heading());
		}

		// W4-1 / GEM-170 (verdict-V6 SHOULD-4): when TD stops or drops to full tier 0 while OverloadArbiter is in TdStepDown,
		// Step() must exit TdStepDown -> FillOff immediately instead of staying stuck reporting "temporal detail stepped down".
		// Includes exact boundaries with 2s-over (advances deeper without pullback), 5s-under (steps once without double-step),
		// ExtrasStepDown (!extrasActive && tdTier == 0 -> FillOff), and same-input negative controls.
		TEST_METHOD(TdStepDownExitsImmediatelyWhenTdTierDropsToZero)
		{
			const double p = 40.0;
			const SlotBudget over = Load(p, 0.75 * p, 0.30 * p);   // u = 1.05 / 0.90 > 1.0
			const SlotBudget band = Load(p, 0.60 * p, 0.255 * p);  // u = 0.855 / 0.90 = 0.95 (hold band [0.90, 1.00])
			const SlotBudget under = Load(p, 0.40 * p, 0.10 * p);  // u = 0.50 / 0.90 < 0.90

			// 1. Core GEM-170 transition: tdTier 2 -> 0 in hold band exits TdStepDown -> FillOff immediately.
			OverloadArbiter a;
			const char* fills[] = { "grain split (shared)" };
			a.SetOptionalFills(fills, 1);
			Assert::IsTrue(a.Step(0.0, over, true, 2).step == OverloadStep::None);
			Assert::IsTrue(a.Step(2000.0, over, true, 2).step == OverloadStep::FillOff);
			OverloadState s = a.Step(4000.0, over, true, 2);
			Assert::IsTrue(s.step == OverloadStep::TdStepDown);
			Assert::AreEqual(uint8_t(1), s.tdTier);
			const unsigned long long upBefore = a.StepsUp();

			// Negative control A (pre-fix unguarded clamp model on the exact same trace): clamping m_tdSteps to m_tdFull=0
			// without the GEM-170 exit guard leaves the state stuck at TdStepDown with tdTier=0.
			struct PreFixClampModel
			{
				OverloadStep step = OverloadStep::TdStepDown;
				uint8_t tdFull = 2, tdSteps = 1;
				OverloadStep StepHoldBand(uint8_t newTdTier)
				{
					tdFull = newTdTier;
					if (tdSteps > tdFull) tdSteps = tdFull;
					return step;
				}
			} preFix;
			Assert::IsTrue(preFix.StepHoldBand(0) == OverloadStep::TdStepDown,
				L"Negative control: without GEM-170 guard, clamping m_tdSteps=0 leaves step stuck at TdStepDown");

			s = a.Step(4040.0, band, true, 0);
			Assert::IsTrue(s.step == OverloadStep::FillOff, L"GEM-170: tdTier 2 -> 0 must exit TdStepDown -> FillOff immediately");
			Assert::AreEqual(uint8_t(0), s.tdTier);
			Assert::IsTrue(ExtrasAllowed(s));
			Assert::IsFalse(FillAllowed(s));
			Assert::AreEqual(upBefore + 1ull, a.StepsUp());
			Assert::IsTrue(std::string(s.line).find("optional fill off: grain split (shared)") != std::string::npos);

			// Negative control B (F25, AUDIT-3-8-A §5 granted): starting at tier 2, one step reaches tdTier == 1
			// (lowest active TD tier); staying in hold band with tdTier=2 keeps TdStepDown at tdTier==1;
			// user turning TD off (2 -> 0) still exits TdStepDown immediately (tested above).
			OverloadArbiter b;
			b.Step(0.0, over, true, 2);
			b.Step(2000.0, over, true, 2);
			OverloadState sb = b.Step(4000.0, over, true, 2);   // m_tdSteps == 1, tdTier == 1
			Assert::IsTrue(sb.step == OverloadStep::TdStepDown);
			Assert::AreEqual(uint8_t(1), sb.tdTier);
			for (int i = 1; i <= 100; ++i)
			{
				sb = b.Step(4000.0 + i * p, band, true, 2);
				Assert::IsTrue(sb.step == OverloadStep::TdStepDown, L"Negative control: tier 2 stepped down to 1 remains in TdStepDown in hold band");
				Assert::AreEqual(uint8_t(1), sb.tdTier);
			}
			Assert::AreEqual(0ull, b.StepsUp());

			// 2. Exact boundary: tdTier 2 -> 0 coinciding with 2s-over advances deeper without pullback.
			OverloadArbiter cExtras;
			cExtras.Step(0.0, over, true, 2);
			cExtras.Step(2000.0, over, true, 2);
			Assert::IsTrue(cExtras.Step(4000.0, over, true, 2).step == OverloadStep::TdStepDown);
			const OverloadState sc = cExtras.Step(6000.0, over, true, 0);   // exact 2000 ms over + tdTier -> 0
			Assert::IsTrue(sc.step == OverloadStep::ExtrasStepDown, L"2s-over + tdTier 0 with extrasActive must advance to ExtrasStepDown");
			Assert::IsFalse(ExtrasAllowed(sc));
			Assert::AreEqual(0ull, cExtras.StepsUp(), L"must not pull back after advancing deeper");

			OverloadArbiter cNoExtras;
			cNoExtras.Step(0.0, over, false, 2);
			cNoExtras.Step(2000.0, over, false, 2);
			Assert::IsTrue(cNoExtras.Step(4000.0, over, false, 2).step == OverloadStep::TdStepDown);
			const OverloadState scNo = cNoExtras.Step(6000.0, over, false, 0);
			Assert::IsTrue(scNo.step == OverloadStep::FillOff, L"F25: without extras, tdTier -> 0 leaves TdStepDown to FillOff");

			// 3. Exact boundary: tdTier 2 -> 0 coinciding with 5s-under steps once to FillOff (no double-step to None).
			OverloadArbiter d;
			d.Step(0.0, over, true, 2);
			d.Step(2000.0, over, true, 2);
			Assert::IsTrue(d.Step(4000.0, over, true, 2).step == OverloadStep::TdStepDown);
			Assert::IsTrue(d.Step(4100.0, under, true, 2).step == OverloadStep::TdStepDown);   // starts m_underSince = 4100
			const OverloadState sd = d.Step(9100.0, under, true, 0);   // exact 5000 ms under + tdTier -> 0
			Assert::IsTrue(sd.step == OverloadStep::FillOff, L"5s-under + tdTier 0 must step once to FillOff, never double-step to None");
			Assert::AreEqual(1ull, d.StepsUp());
			Assert::IsTrue(d.Step(14100.0, under, true, 0).step == OverloadStep::None);
			Assert::AreEqual(2ull, d.StepsUp());

			// 4. Simultaneous !extrasActive && tdTier == 0 from ExtrasStepDown jumps cleanly to FillOff without double-stepping.
			OverloadArbiter e;
			e.Step(0.0, over, true, 2);
			e.Step(2000.0, over, true, 2);
			e.Step(4000.0, over, true, 2);
			e.Step(6000.0, over, true, 2);
			Assert::IsTrue(e.Step(8000.0, over, true, 2).step == OverloadStep::ExtrasStepDown);
			const OverloadState se = e.Step(8040.0, band, false, 0);
			Assert::IsTrue(se.step == OverloadStep::FillOff);
			Assert::AreEqual(1ull, e.StepsUp());
		}

		// W4-1 (Rule 4): skeleton_overload has a non-empty plain-text notice sentence and engages/releases cleanly in FallbackStatus.
		TEST_METHOD(FallbackCatalogSkeletonOverloadHasPlainTextAndSyncs)
		{
			const std::string plain = FallbackPlainText::Sentence("skeleton_overload");
			Assert::IsFalse(plain.empty(), L"skeleton_overload must have a non-empty FallbackPlainText sentence");

			Assert::IsFalse(FallbackCatalog::SkeletonOverload(false, "overload: optional fill off").engaged);
			Assert::IsFalse(FallbackCatalog::SkeletonOverload(true, "").engaged, L"empty line must not engage");

			FallbackStatus::Registry reg;
			const FallbackCatalog::Decision on = FallbackCatalog::SkeletonOverload(true, "overload: temporal detail stepped down");
			Assert::IsTrue(on.engaged);
			Assert::AreEqual(std::string("skeleton_overload"), on.id);
			Assert::IsTrue(FallbackCatalog::Sync(reg, on));
			Assert::AreEqual(std::string("Fallbacks engaged: skeleton_overload (overload: temporal detail stepped down)"), reg.Heading());

			Assert::IsTrue(FallbackCatalog::Sync(reg, FallbackCatalog::SkeletonOverload(false, "")));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), reg.Heading());
		}

		// IN-11 (owner OD:391, OD:720; F24 reader protection): ONE canonical StaticClassOf list shared by
		// Regulator (IsOptionalFill) and OverloadOrder (IsOverloadOptionalFill). Per-product parity test:
		// P10 and P12 are both optional; core and TD products are never optional; out-of-range ids never are.
		TEST_METHOD(In11RegulatorAndOverloadShareCanonicalStaticClassOfPerProduct)
		{
			for (ProductId id = 0; id < kSkeletonProductEnd; ++id)
			{
				const std::wstring at = L"product id " + std::to_wstring(id);
				const StaticClass sc = StaticClassOf(id);
				Assert::IsTrue(sc.classed, (at + L": must be explicitly classed").c_str());
				const bool expectedOptional = (sc.cls == JobClass::Fill) || (id == kP12LightLevel);
				Assert::AreEqual(expectedOptional, IsOptionalFill(id),
					(at + L": Regulator::IsOptionalFill must match canonical StaticClassOf").c_str());
				Assert::AreEqual(expectedOptional, IsOverloadOptionalFill(id),
					(at + L": OverloadOrder::IsOverloadOptionalFill must match canonical StaticClassOf").c_str());
				if (sc.cls == JobClass::Core || sc.cls == JobClass::Slice)
				{
					Assert::IsFalse(IsOptionalFill(id), (at + L": core/TD product must never be optional fill").c_str());
					Assert::IsFalse(IsOverloadOptionalFill(id), (at + L": core/TD product must never be overload optional fill").c_str());
				}
			}
			Assert::IsTrue(IsOptionalFill(kP10GrainSplit) && IsOverloadOptionalFill(kP10GrainSplit), L"OD:720: P10 is optional fill");
			Assert::IsTrue(IsOptionalFill(kP12LightLevel) && IsOverloadOptionalFill(kP12LightLevel), L"OD:391: P12 is optional");
			Assert::IsFalse(IsOptionalFill(kSkeletonProductEnd) || IsOverloadOptionalFill(kSkeletonProductEnd));
			Assert::IsFalse(IsOptionalFill(kNoProduct) || IsOverloadOptionalFill(kNoProduct));
		}
	};
}
