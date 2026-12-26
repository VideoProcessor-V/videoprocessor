// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Queue/timing policy (2026-10-24 draft, branch feat/motion-timing-extract). CPU only.
//
//  - VpFixedBudgetPolicy == a FROZEN copy of the renderer host's code at integ/batch1 2f75d36d (d0212534
//    plus the re-audit MED 1 frame-start rule, e9f27487) (UpdateQueueDelayHold,
//    PrefillTargetLocked, HoldTicksUntilDueLocked, the RenderLoop backlog block) over a sweep:
//    commit (a) is a byte-identical move of the decisions.
//  - the 4/3/2 ladder, the capacity cap, the held shed (exact late frames, run of late heads), the
//    age gate from the frame's START;
//  - either/or: BillQueuePolicy is upstream's behaviour; the Original pathway served by the VP
//    policy decides like upstream on a frame-count queue; selection rules;
//  - the one look-ahead walk == the old SelectLookaheadWalk, and its preparation view == upstream's
//    SelectActivePicturePreparation (v1.4.02, reference copy below).

#include <VP-V/core/RateBounds.h>
#include <VP-V/modules/input/queue_timing/VpQueueRules.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/core/vprenderer/QueueLookaheadWalk.h>
#include <VP-V/core/vprenderer/QueueTimingPolicy.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace QueueTimingPolicy;

namespace
{
	// ---- Reference host model for PlanHold / QueueTarget / Ticks / Backlog (updated for F8 steady delay) ----
	struct FrozenHold { bool active = false; double holdMs = 0, transferMs = 0, fraction = 0, fixedMs = 0; size_t targetFrames = 0; std::string note; int queueFrames = 0; bool degraded = false; };

	FrozenHold FrozenUpdateQueueDelayHold(int budgetMs, bool originalPathway, bool lowLatency, double sourceRateHz,
		double signalRateHz, double displayHz, bool renderAheadActive, double lead, size_t credit, size_t capacity)
	{
		if (originalPathway)
			budgetMs = 0;
		DelayBudget::Plan plan;
		double transferMs = 0.0;
		std::string budgetNote;
		bool budgetBelowFixedCosts = false;
		if (budgetMs > 0 && sourceRateHz > 0.0 && !lowLatency)
		{
			DelayBudget::Model model;
			if (displayHz > 0.0)
			{
				model.refreshHz = displayHz;
				if (renderAheadActive)
				{
					const double ps = 1.0 / sourceRateHz;
					model.renderAheadMs = (std::max)(0.0, lead - static_cast<double>(credit) * ps) * 1000.0;
					budgetNote = "render-ahead on: the total across frame rates is not verified yet (PENDING-RA)";
				}
				const DelayBudget::Inputs budgetInputs = DelayBudget::InputsFor(budgetMs, sourceRateHz, model, signalRateHz);
				transferMs = budgetInputs.captureTransferMs;
				plan = DelayBudget::Compute(budgetInputs);
				if (!plan.feasible)
				{
					budgetBelowFixedCosts = true;
					const double shortestMs = plan.fixedMs > 0.0
						? std::ceil(plan.fixedMs - DelayBudget::kExactFitTolerance)
						: 0.0;
					char text[192] = {};
					std::snprintf(text, sizeof(text),
						"delay budget %d ms <= fixed pipeline cost %.0f ms (shortest possible delay %.0f ms); hold off, smallest queue",
						budgetMs, plan.fixedMs, shortestMs);
					budgetNote = text;
				}
				else
				{
					const double periodMs = 1000.0 / sourceRateHz;
					const size_t needed = DelayBudget::QueueCapacityFor(plan.holdMs, periodMs);
					if (needed > capacity)
					{
						const double reachableMs = plan.fixedMs + DelayBudget::HoldForCapacity(capacity, periodMs);
						const DelayBudget::Plan cut = DelayBudget::Compute(DelayBudget::InputsFor(reachableMs, sourceRateHz, model, signalRateHz));
						char text[192] = {};
						std::snprintf(text, sizeof(text), "queue_size %zu holds %.0f of %d ms at %.3f Hz (needs %zu); raise queue_size", capacity,
							cut.feasible ? cut.fixedMs + cut.holdMs : 0.0, budgetMs, sourceRateHz, needed);
						budgetNote = text;
						plan = cut;
						if (!plan.feasible)
							budgetBelowFixedCosts = true;
					}
				}
			}
			else
				budgetNote = "display refresh not known yet; frame-count queue";
		}
		FrozenHold next;
		next.active = plan.feasible;
		next.holdMs = next.active ? plan.holdMs : 0.0;
		next.transferMs = next.active ? transferMs : 0.0;
		next.fraction = next.active ? plan.holdFraction : 0.0;
		next.fixedMs = plan.fixedMs;
		next.targetFrames = next.active ? plan.queueTargetFrames : (budgetBelowFixedCosts ? size_t{ 1 } : size_t{ 0 });
		next.note = budgetNote;
		next.queueFrames = plan.queueFrames;
		next.degraded = plan.degraded || budgetBelowFixedCosts;
		return next;
	}

	size_t FrozenPrefill(bool useFrameQueue, const FrozenHold& hold, size_t lockedFilmTarget, size_t capacity, size_t credit,
		size_t floor, bool fixes)
	{
		if (!useFrameQueue)
			return 1;
		if (!hold.active && hold.fixedMs > 0.0 && hold.targetFrames == 1)
			return 1;
		const size_t desired = hold.active ? AlphaQueuePolicy::ClampDesiredDepthToCapacity(hold.targetFrames, capacity) : lockedFilmTarget;
		return VpQueueRules::CombineQueueTarget(desired, credit, floor, fixes);
	}

	int64_t FrozenTicks(const FrozenHold& hold, bool timeline, bool fileFrame, int64_t arrival, bool arrivalIsFrameStart, int64_t enqueue,
		int64_t now, int64_t freq)
	{
		if (!hold.active || timeline)
			return 0;
		const int64_t since = arrival != 0 ? arrival : enqueue;
		if (fileFrame || since == 0)
			return 0;
		if (freq <= 0)
			return 0;
		const double waitMs = DelayBudget::WaitAfterTimestampMs(hold.holdMs, hold.transferMs, arrival != 0 && arrivalIsFrameStart);
		const int64_t due = since + static_cast<int64_t>(waitMs * static_cast<double>(freq) / 1000.0);
		return due > now ? due - now : 0;
	}

	struct FrozenBacklog { bool recovered = false, held = false; size_t heldDrop = 0; };

	FrozenBacklog FrozenBacklogBlock(size_t queueBefore, size_t target, double oldestMs, double cycleMs, double captureRateHz,
		double signalRateHz, double frontFilmHz, bool fixes, bool file, bool qpc, const FrozenHold& hold, double headAgeMs, bool headIsFrameStart, unsigned& run)
	{
		FrozenBacklog r;
		const double queueRateHz = fixes ? VpQueueRules::QueueFrameRateHz(frontFilmHz, signalRateHz) : captureRateHz;
		r.recovered = !file && VpQueueRules::ShouldRecoverBacklog(queueBefore, target, oldestMs, cycleMs, queueRateHz, fixes);
		const bool heldEvaluated = !r.recovered && hold.active && qpc && !file && queueBefore > 0;
		if (!heldEvaluated)
			run = 0;
		if (heldEvaluated)
		{
			const double heldMs = DelayBudget::WaitAfterTimestampMs(hold.holdMs, hold.transferMs, headIsFrameStart);
			r.held = VpQueueRules::ShouldShedHeldBacklog(queueBefore, target, headAgeMs, heldMs, queueRateHz) ||
				VpQueueRules::ShouldShedHeldExcess(queueBefore, target, headAgeMs, heldMs, queueRateHz, run, hold.holdMs);
			if (r.held)
				r.heldDrop = VpQueueRules::HeldShedFrames(queueBefore, target, headAgeMs, heldMs, queueRateHz);
			r.recovered = r.held && r.heldDrop > 0;
		}
		return r;
	}

	// ---- upstream v1.4.02 SelectActivePicturePreparation (reference copy, billslack2 b1415da4) ---
	template<typename Queue>
	std::vector<size_t> UpstreamPreparation(const Queue& queue, size_t configured, size_t maxLookahead, size_t requiredOutward)
	{
		auto indices = AlphaQueuePolicy::SelectActivePicturePreview(queue, configured, maxLookahead).indices;
		size_t outwardFrames = 0;
		for (size_t index = 1; index < queue.size() && outwardFrames < requiredOutward; ++index)
		{
			if (queue[index].cadenceRepeat) continue;
			indices.push_back(index);
			++outwardFrames;
		}
		std::sort(indices.begin(), indices.end());
		indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
		return indices;
	}

	struct Q { bool cadenceRepeat = false; };

	HoldPlan ToPlan(const FrozenHold& f)
	{
		HoldPlan p;
		p.active = f.active; p.holdMs = f.holdMs; p.transferMs = f.transferMs; p.fraction = f.fraction; p.fixedMs = f.fixedMs; p.targetFrames = f.targetFrames;
		return p;
	}

	const double kRates[] = { 24000.0 / 1001.0, 24.0, 25.0, 30000.0 / 1001.0, 30.0, 48.0, 50.0, 60000.0 / 1001.0, 60.0, 120.0 };
}

namespace VpvTests
{
	TEST_CLASS(QueueTimingPolicy)
	{
	public:
		TEST_METHOD(PlanHoldMatchesFrozenHost)
		{
			VpQueueTiming::VpFixedBudgetPolicy policy;
			size_t cases = 0;
			for (int budget : { 0, 120, 184, 200, 226, 250, 268, 400 })
				for (double rate : kRates)
					for (double display : { 0.0, 60.0, 59.94, 120.0 })
						for (int flags = 0; flags < 16; ++flags)
							for (size_t capacity : { size_t{ 1 }, size_t{ 5 }, size_t{ 8 }, size_t{ 16 } })
							{
								const bool original = flags & 1, low = (flags & 2) != 0, ra = (flags & 4) != 0;
								const double signal = (flags & 8) ? 60.0 : 0.0;
								policy.SetOptions({ original, true });
								HoldContext c;
								c.budgetMs = budget; c.sourceRateHz = rate; c.signalRateHz = signal; c.displayHz = display;
								c.lowLatency = low; c.renderAheadActive = ra; c.renderAheadLeadSeconds = ra ? 0.05 : 0.0;
								c.renderAheadCreditFrames = ra ? 1 : 0; c.queueCapacity = capacity;
								const HoldPlan p = policy.PlanHold(c);
								const FrozenHold f = FrozenUpdateQueueDelayHold(budget, original, low, rate, signal, display, ra,
									c.renderAheadLeadSeconds, c.renderAheadCreditFrames, capacity);
								Assert::AreEqual(f.active, p.active);
								Assert::AreEqual(f.holdMs, p.holdMs);
								Assert::AreEqual(f.transferMs, p.transferMs);
								Assert::AreEqual(f.fraction, p.fraction);
								Assert::AreEqual(f.targetFrames, p.targetFrames);
								Assert::IsTrue(f.note == p.note);
								Assert::AreEqual(f.queueFrames, p.queueFrames);
								Assert::AreEqual(f.degraded, p.degraded);
								++cases;
							}
			Assert::IsTrue(cases > 10000);
		}

		TEST_METHOD(TargetTicksAndBacklogMatchFrozenHost)
		{
			std::mt19937 rng(20261024);
			auto u = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
			auto n = [&](int a, int b) { return std::uniform_int_distribution<int>(a, b)(rng); };
			VpQueueTiming::VpFixedBudgetPolicy policy;
			BacklogRunState run;
			unsigned frozenRun = 0;
			for (int i = 0; i < 200000; ++i)
			{
				const bool fixes = n(0, 3) != 0;
				policy.SetOptions({ false, fixes });
				const double rate = kRates[n(0, 9)];
				const FrozenHold fh = n(0, 2) ? FrozenUpdateQueueDelayHold(n(150, 400), false, false, rate, 0.0, 60.0, false, 0, 0, 16) : FrozenHold{};
				const HoldPlan hold = ToPlan(fh);
				TargetContext t;
				t.useFrameQueue = n(0, 9) != 0; t.capacity = n(1, 16); t.configuredDepth = n(1, 8);
				t.cadenceScaledDepth = n(1, 8); t.renderAheadCreditFrames = n(0, 2); t.lookaheadFloor = n(0, 6); t.hold = hold;
				const size_t target = policy.QueueTarget(t);
				Assert::AreEqual(FrozenPrefill(t.useFrameQueue, fh, t.cadenceScaledDepth, t.capacity, t.renderAheadCreditFrames,
					t.lookaheadFloor, fixes), target);

				DueContext d;
				d.hold = hold; d.timelineActive = n(0, 4) == 0; d.fileFrame = n(0, 9) == 0;
				d.qpcFrequency = n(0, 9) ? 10000000 : 0; d.nowQpc = 1000000000LL + n(0, 5000000);
				d.arrivalQpc = n(0, 2) ? d.nowQpc - n(0, 4000000) : 0; d.enqueueQpc = n(0, 4) ? d.nowQpc - n(0, 3000000) : 0;
				d.arrivalIsFrameStart = n(0, 2) != 0;
				Assert::AreEqual(FrozenTicks(fh, d.timelineActive, d.fileFrame, d.arrivalQpc, d.arrivalIsFrameStart, d.enqueueQpc, d.nowQpc,
					d.qpcFrequency),
					policy.TicksUntilDue(d));

				BacklogContext b;
				b.queueBefore = n(0, 20); b.target = n(1, 12); b.oldestQueuedAgeMs = u(0, 600); b.renderCycleMs = u(0, 120);
				b.captureRateHz = rate; b.measuredSignalRateHz = n(0, 1) ? rate : 0.0; b.frontFilmHz = n(0, 3) ? 0.0 : 23.976;
				b.fileSource = n(0, 19) == 0; b.qpcAvailable = n(0, 19) != 0; b.hold = hold; b.headArrivalAgeMs = u(0, 600);
				b.headArrivalIsFrameStart = n(0, 2) != 0;
				const BacklogDecision got = policy.EvaluateBacklog(b, run);
				const FrozenBacklog want = FrozenBacklogBlock(b.queueBefore, b.target, b.oldestQueuedAgeMs, b.renderCycleMs, b.captureRateHz,
					b.measuredSignalRateHz, b.frontFilmHz, fixes, b.fileSource, b.qpcAvailable, fh, b.headArrivalAgeMs, b.headArrivalIsFrameStart, frozenRun);
				Assert::AreEqual(want.recovered, got.recover);
				Assert::AreEqual(frozenRun, run.heldExcessRun);
				if (want.recovered)
				{
					Assert::AreEqual(want.held, got.trigger == Trigger::HeldBacklog);
					Assert::AreEqual(want.held ? want.heldDrop : std::numeric_limits<size_t>::max(), got.maxDrop);
					Assert::AreEqual(!want.held, got.restartsTiming);
				}
			}
		}

		TEST_METHOD(LadderFourThreeTwoAndCapacityCap)
		{
			VpQueueTiming::VpFixedBudgetPolicy policy;
			const std::vector<double> film = { 24000.0 / 1001.0 };
			const double zeroFixedMs = DelayBudget::Compute(DelayBudget::InputsFor(200.0, film[0], DelayBudget::Model())).fixedMs;
			for (int frames : { 4, 3, 2, 1, 0 })
			{
				HoldContext c;
				// F8: 4..1 frames via BudgetForFrames (or fixedMs + 10 ms for 0 ahead); hold stays ACTIVE for all > fixedCosts.
				c.budgetMs = frames > 0
					? static_cast<int>(DelayBudget::BudgetForFrames(frames, film))
					: static_cast<int>(std::ceil(zeroFixedMs + 10.0));
				c.sourceRateHz = film[0]; c.displayHz = 60.0; c.queueCapacity = 16;
				const HoldPlan p = policy.PlanHold(c);
				Assert::IsTrue(p.active);
				Assert::AreEqual(frames, p.queueFrames);
				Assert::AreEqual(frames < 4, p.degraded);
				Assert::IsTrue(p.note.empty());
				Assert::AreEqual(static_cast<double>(c.budgetMs), p.fixedMs + p.holdMs, 1e-6);
			}
			// F8: budget <= fixedCosts turns hold off, uses smallest queue (1), and visibly names shortest possible delay.
			HoldContext tooShort;
			tooShort.budgetMs = 60; tooShort.sourceRateHz = film[0]; tooShort.displayHz = 60.0; tooShort.queueCapacity = 16;
			const HoldPlan shortPlan = policy.PlanHold(tooShort);
			Assert::IsFalse(shortPlan.active);
			Assert::AreEqual(size_t{ 1 }, shortPlan.targetFrames);
			Assert::IsTrue(shortPlan.degraded);
			Assert::IsFalse(shortPlan.note.empty());   // visible, never log-only
			Assert::IsTrue(shortPlan.note.find("shortest possible delay") != std::string::npos);
			TargetContext shortTarget;
			shortTarget.useFrameQueue = true; shortTarget.capacity = 16; shortTarget.cadenceScaledDepth = 4; shortTarget.hold = shortPlan;
			Assert::AreEqual(size_t{ 1 }, policy.QueueTarget(shortTarget));
			// Capacity cap: 268 ms at 60p wants ~13 slots; a queue_size of 6 cuts the hold, visibly.
			HoldContext cap;
			cap.budgetMs = 268; cap.sourceRateHz = 60.0; cap.displayHz = 60.0; cap.queueCapacity = 6;
			const HoldPlan cut = policy.PlanHold(cap);
			Assert::IsTrue(cut.note.find("raise queue_size") != std::string::npos);
			Assert::IsTrue(DelayBudget::QueueCapacityFor(cut.holdMs, 1000.0 / 60.0) <= 6);
		}

		TEST_METHOD(HeldShedDropsExactlyTheLateFramesAndKeepsTiming)
		{
			VpQueueTiming::VpFixedBudgetPolicy policy;
			BacklogRunState run;
			BacklogContext b;
			b.hold.active = true; b.hold.holdMs = 100.0; b.hold.transferMs = 1000.0 / 24.0;
			b.captureRateHz = 24.0; b.measuredSignalRateHz = 24.0; b.queueBefore = 9; b.target = 4;
			b.oldestQueuedAgeMs = 0.0; b.renderCycleMs = 1.0;
			b.headArrivalIsFrameStart = true;   // a hardware frame-start time: the transfer counts
			b.headArrivalAgeMs = b.hold.transferMs + b.hold.holdMs + 3.4 * (1000.0 / 24.0);   // 3.4 frames late
			const BacklogDecision d = policy.EvaluateBacklog(b, run);
			Assert::IsTrue(d.recover);
			Assert::IsTrue(d.trigger == Trigger::HeldBacklog);
			Assert::AreEqual(size_t{ 3 }, d.maxDrop);
			Assert::IsFalse(d.restartsTiming);
		}

		TEST_METHOD(HeldExcessNeedsASustainedRun)
		{
			VpQueueTiming::VpFixedBudgetPolicy policy;
			BacklogRunState run;
			BacklogContext b;
			b.hold.active = true; b.hold.holdMs = 120.0; b.captureRateHz = 60.0; b.measuredSignalRateHz = 60.0;
			b.queueBefore = 9; b.target = 7; b.renderCycleMs = 1.0;
			b.headArrivalAgeMs = 120.0 + 1.5 * (1000.0 / 60.0);   // 1.5 frames late: excess, not backlog
			const unsigned needed = 30;   // max(8, round(0.5 x 60))
			for (unsigned i = 1; i < needed; ++i)
				Assert::IsFalse(policy.EvaluateBacklog(b, run).recover);
			Assert::IsTrue(policy.EvaluateBacklog(b, run).recover);
			Assert::AreEqual(0u, run.heldExcessRun);
			// A skipped evaluation (file frame) breaks a run.
			policy.EvaluateBacklog(b, run);
			b.fileSource = true;
			policy.EvaluateBacklog(b, run);
			Assert::AreEqual(0u, run.heldExcessRun);
		}

		TEST_METHOD(AgeGateCountsFromTheFrameStartTransferOnce)
		{
			VpQueueTiming::VpFixedBudgetPolicy policy;
			DueContext d;
			d.hold.active = true; d.hold.holdMs = 150.0; d.hold.transferMs = 1000.0 / 24.0;
			d.qpcFrequency = 10000000; d.nowQpc = 50000000;
			d.arrivalQpc = d.nowQpc - 1000000;   // started 100 ms ago
			d.enqueueQpc = d.nowQpc;             // enqueued now: must NOT be used when the arrival is known
			d.arrivalIsFrameStart = true;        // a hardware frame-start time: transfer, then hold
			const int64_t ticks = policy.TicksUntilDue(d);
			const double expectMs = 150.0 + 1000.0 / 24.0 - 100.0;
			Assert::AreEqual(expectMs, static_cast<double>(ticks) / 10000.0, 0.001);
			// A callback / enqueue time (re-audit MED 1): the frame is already received - the hold alone.
			d.arrivalIsFrameStart = false;
			Assert::AreEqual(150.0 - 100.0, static_cast<double>(policy.TicksUntilDue(d)) / 10000.0, 0.001);
			d.timelineActive = true;   // the timeline realises the hold by steering, never an age gate
			Assert::AreEqual(int64_t{ 0 }, policy.TicksUntilDue(d));
		}

		TEST_METHOD(UpstreamPolicyIsUpstreamBehaviour)
		{
			BillQueuePolicy bill;
			BacklogRunState run;
			run.heldExcessRun = 5;
			HoldContext h; h.budgetMs = 268; h.sourceRateHz = 24.0; h.displayHz = 60.0; h.queueCapacity = 16;
			Assert::IsFalse(bill.PlanHold(h).active);   // no timed hold upstream
			TargetContext t; t.configuredDepth = 9; t.capacity = 6; t.renderAheadCreditFrames = 2; t.lookaheadFloor = 5;
			Assert::AreEqual(size_t{ 6 }, bill.QueueTarget(t));   // ClampDesiredDepthToCapacity only
			DueContext d; d.hold.active = true; d.hold.holdMs = 100; d.qpcFrequency = 1; d.arrivalQpc = 1;
			Assert::AreEqual(int64_t{ 0 }, bill.TicksUntilDue(d));
			std::mt19937 rng(7);
			for (int i = 0; i < 20000; ++i)
			{
				BacklogContext b;
				b.queueBefore = rng() % 16; b.target = 1 + rng() % 8; b.oldestQueuedAgeMs = (rng() % 4000) / 10.0;
				b.renderCycleMs = (rng() % 1000) / 10.0; b.captureRateHz = kRates[rng() % 10];
				const BacklogDecision got = bill.EvaluateBacklog(b, run);
				Assert::AreEqual(AlphaQueuePolicy::ShouldRecoverBacklog(b.queueBefore, b.target, b.oldestQueuedAgeMs, b.renderCycleMs,
					b.captureRateHz), got.recover);
				Assert::IsTrue(got.restartsTiming);
			}
			Assert::AreEqual(0u, run.heldExcessRun);
		}

		TEST_METHOD(OriginalPathwayDecidesLikeUpstreamOnAFrameCountQueue)
		{
			// Today's Original pathway (VP policy, original options: budget off, queue_timing_fixes off)
			// equals upstream when the host applies no cadence scaling and no render-ahead credit -
			// the precondition for handing the Original pathway to BillQueuePolicy (separate commit).
			VpQueueTiming::VpFixedBudgetPolicy original({ true, false });
			BillQueuePolicy bill;
			BacklogRunState r1, r2;
			std::mt19937 rng(11);
			for (int i = 0; i < 20000; ++i)
			{
				HoldContext h; h.budgetMs = 100 + rng() % 300; h.sourceRateHz = kRates[rng() % 10]; h.displayHz = 60.0; h.queueCapacity = 16;
				const HoldPlan ph = original.PlanHold(h);
				Assert::IsFalse(ph.active);
				Assert::IsTrue(ph.note.empty());
				TargetContext t; t.configuredDepth = 1 + rng() % 8; t.capacity = 1 + rng() % 16;
				t.cadenceScaledDepth = AlphaQueuePolicy::ClampDesiredDepthToCapacity(t.configuredDepth, t.capacity);
				t.lookaheadFloor = rng() % 6;
				Assert::AreEqual(bill.QueueTarget(t), original.QueueTarget(t));
				BacklogContext b;
				b.queueBefore = rng() % 16; b.target = 1 + rng() % 8; b.oldestQueuedAgeMs = (rng() % 4000) / 10.0;
				b.renderCycleMs = (rng() % 1000) / 10.0; b.captureRateHz = kRates[rng() % 10]; b.measuredSignalRateHz = 59.94;
				const BacklogDecision a = original.EvaluateBacklog(b, r1), c = bill.EvaluateBacklog(b, r2);
				Assert::AreEqual(c.recover, a.recover);
				if (a.recover)
					Assert::IsTrue(a.trigger == c.trigger);
			}
		}

		TEST_METHOD(EitherOrSelection)
		{
			using VpQueueTiming::Selection;
			Assert::IsTrue(VpQueueTiming::Select(false, false, false) == Selection::Vp);           // default: ours
			Assert::IsTrue(VpQueueTiming::Select(true, false, false) == Selection::Upstream);      // user picks upstream
			Assert::IsTrue(VpQueueTiming::Select(false, true, false) == Selection::Vp);            // commit (a): Original via VP options
			Assert::IsTrue(VpQueueTiming::Select(false, true, true) == Selection::Upstream);       // after the hand-over: Original = Bill
			VpQueueTiming::VpFixedBudgetPolicy vp;
			BillQueuePolicy bill;
			const IQueueTimingPolicy* policies[] = { &vp, &bill };
			Assert::IsTrue(policies[0]->GetKind() == Kind::External);
			Assert::IsTrue(policies[1]->GetKind() == Kind::Upstream);
			Assert::IsTrue(std::string("upstream") == policies[1]->Name());
		}

		// Upstream's AlphaQueuePolicy.h keeps its literal 10..240 rate bound (the file stays his); it must
		// equal VP's CaptureRateBounds so the general-rate rule (vp-general-not-fixed) still holds.
		TEST_METHOD(UpstreamRateBoundEqualsCaptureRateBounds)
		{
			for (double hz : { 0.0, 9.999, 10.0, 10.001, 23.976, 60.0, 239.999, 240.0, 240.001, 1000.0, -1.0 })
				Assert::AreEqual(CaptureRateBounds::Accepts(hz) ? hz : AlphaQueuePolicy::DEFAULT_FRAME_RATE_HZ,
					AlphaQueuePolicy::ValidFrameRateOrDefault(hz));
		}

		TEST_METHOD(OneWalkEqualsOldWalkAndUpstreamPreparation)
		{
			std::mt19937 rng(3);
			for (int i = 0; i < 50000; ++i)
			{
				std::vector<Q> queue(rng() % 12);
				for (Q& q : queue) q.cadenceRepeat = rng() % 4 == 0;
				QueueLookaheadWalk::WalkRequest r;
				r.activePictureConfigured = rng() % 6; r.maxActivePicture = 1 + rng() % 4; r.statisticsDepth = rng() % 8;
				r.outwardFutureFrames = rng() % 4;
				const auto walk = QueueLookaheadWalk::SelectWalk(queue, r);
				const auto old = VpQueueRules::SelectLookaheadWalk(queue, r.activePictureConfigured, r.statisticsDepth, r.maxActivePicture);
				Assert::IsTrue(old.window.indices == walk.window.indices);
				Assert::AreEqual(old.window.availableFutureFrames, walk.window.availableFutureFrames);
				Assert::AreEqual(old.window.effectiveFutureFrames, walk.window.effectiveFutureFrames);
				Assert::AreEqual(old.activePictureFrames, walk.activePictureFrames);
				Assert::IsTrue(UpstreamPreparation(queue, r.activePictureConfigured, r.maxActivePicture, r.outwardFutureFrames) == walk.preparation);
				// With no statistics observer, the active-picture view is upstream's preview exactly.
				QueueLookaheadWalk::WalkRequest plain = r;
				plain.statisticsDepth = 0;
				const auto pw = QueueLookaheadWalk::SelectWalk(queue, plain);
				Assert::IsTrue(AlphaQueuePolicy::SelectActivePicturePreview(queue, r.activePictureConfigured, r.maxActivePicture).indices ==
					QueueLookaheadWalk::ActivePictureView(pw));
			}
		}

		// R30: ShouldShedLowLatencyExcess unit boundary (derived 0.5 s sustained window, min 8 frames).
		TEST_METHOD(ShouldShedLowLatencyExcessBoundariesAndRateScaling)
		{
			// 60p -> derived window = max(8, lround(0.5 * 60)) = 30 frames.
			{
				unsigned run = 0;
				for (unsigned f = 1; f < 30; ++f)
				{
					Assert::IsFalse(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, 60.0, run));
					Assert::AreEqual(f, run);
				}
				Assert::IsTrue(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, 60.0, run),
					L"60p triggers at frame 30 (0.5 s sustained excess)");
				Assert::AreEqual(0u, run, L"run resets to 0 after triggering");
			}

			// 24p -> derived window = max(8, lround(0.5 * 24)) = 12 frames.
			{
				unsigned run = 0;
				for (unsigned f = 1; f < 12; ++f)
				{
					Assert::IsFalse(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, 24.0, run));
					Assert::AreEqual(f, run);
				}
				Assert::IsTrue(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, 24.0, run),
					L"24p triggers at frame 12 (0.5 s sustained excess)");
				Assert::AreEqual(0u, run);
			}

			// Low rate (12p -> 0.5 * 12 = 6 -> clamped to 8-frame floor).
			{
				unsigned run = 0;
				for (unsigned f = 1; f < 8; ++f)
					Assert::IsFalse(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, 12.0, run));
				Assert::IsTrue(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, 12.0, run),
					L"12p clamps to derived 8-frame minimum window");
				Assert::AreEqual(0u, run);
			}

			// Transient 1-frame excursions at 24p and 60p NEVER trigger (dip resets run to 0).
			for (double hz : { 24.0, 60.0 })
			{
				unsigned run = 0;
				for (int i = 0; i < 100; ++i)
				{
					Assert::IsFalse(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, hz, run));
					Assert::AreEqual(1u, run);
					Assert::IsFalse(VpQueueRules::ShouldShedLowLatencyExcess(2, 2, hz, run));
					Assert::AreEqual(0u, run);
				}
			}

			// 29 frames excess at 60p interrupted by 1 on-target frame resets run and does NOT trigger on the next 29.
			{
				unsigned run = 0;
				for (int i = 0; i < 29; ++i)
					Assert::IsFalse(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, 60.0, run));
				Assert::AreEqual(29u, run);
				Assert::IsFalse(VpQueueRules::ShouldShedLowLatencyExcess(2, 2, 60.0, run));
				Assert::AreEqual(0u, run);
				for (int i = 0; i < 29; ++i)
					Assert::IsFalse(VpQueueRules::ShouldShedLowLatencyExcess(3, 2, 60.0, run));
				Assert::AreEqual(29u, run);
			}
		}

		// R30: VpFixedBudgetPolicy::EvaluateBacklog deterministic low-latency shed on 60p target=2 queue_size=4
		// latched at depth 3 (50 ms age, 16.67 ms render cycle), with mandatory in-test negative control proving
		// lowLatency=false latches permanently at depth 3 across 120 frames, plus Original pathway protection.
		TEST_METHOD(LowLatencySustainedExcessShedsCleanlyWithNegativeControlAndOriginalPathwayProtection)
		{
			auto makeLatchedContext = [](size_t depth) {
				BacklogContext c;
				c.queueBefore = depth;
				c.target = 2;
				c.oldestQueuedAgeMs = 50.0;      // 3 * 16.67 ms (excess beyond target = 16.67 ms << 100 ms stale threshold)
				c.renderCycleMs = 16.67;         // well below 50 ms MINIMUM_RENDER_STALL_MS
				c.captureRateHz = 60.0;
				c.measuredSignalRateHz = 60.0;
				c.hold.active = false;           // PlanHold disables delay hold in low-latency mode
				c.fileSource = false;
				return c;
			};

			const BacklogContext latched3 = makeLatchedContext(3);

			// 1. In-Test Negative Control (unprotected baseline: lowLatency = false):
			//    On the exact same latched depth-3 input, recovery NEVER triggers across 120 frames.
			{
				VpQueueTiming::Options opt;
				opt.originalPathway = false;
				opt.queueTimingFixes = true;
				opt.lowLatency = false;
				VpQueueTiming::VpFixedBudgetPolicy unprotected(opt);
				BacklogRunState run;
				for (int f = 1; f <= 120; ++f)
				{
					const BacklogDecision d = unprotected.EvaluateBacklog(latched3, run);
					Assert::IsFalse(d.recover,
						L"negative control: without lowLatency shed, 60p depth 3 latches permanently across 120 frames");
				}
				Assert::AreEqual(0u, run.heldExcessRun);
			}

			// 2. Protected Path (lowLatency = true): triggers HeldBacklog (maxDrop=1, restartsTiming=false)
			//    at frame 30 (0.5 s), returning cleanly to target=2 without restarting timing.
			{
				VpQueueTiming::Options opt;
				opt.originalPathway = false;
				opt.queueTimingFixes = true;
				opt.lowLatency = true;
				VpQueueTiming::VpFixedBudgetPolicy policy(opt);
				BacklogRunState run;
				for (unsigned f = 1; f < 30; ++f)
				{
					const BacklogDecision d = policy.EvaluateBacklog(latched3, run);
					Assert::IsFalse(d.recover, L"must not trigger before 0.5 s (30 frames) at 60p");
					Assert::AreEqual(f, run.heldExcessRun);
				}
				const BacklogDecision shed = policy.EvaluateBacklog(latched3, run);
				Assert::IsTrue(shed.recover, L"low-latency sustained excess sheds at frame 30");
				Assert::IsTrue(shed.trigger == Trigger::HeldBacklog, L"shed reports Trigger::HeldBacklog");
				Assert::AreEqual(size_t{ 1 }, shed.maxDrop, L"drops exact excess (queueBefore 3 - desired 2 == 1)");
				Assert::IsFalse(shed.restartsTiming, L"shed preserves timing lock (restartsTiming == false)");
				Assert::AreEqual(0u, run.heldExcessRun, L"run resets to 0 after shed");

				// After dropping 1 frame back to target=2, queue stays calm with 0 further recoveries.
				const BacklogContext onTarget = makeLatchedContext(2);
				for (int f = 0; f < 60; ++f)
				{
					const BacklogDecision d = policy.EvaluateBacklog(onTarget, run);
					Assert::IsFalse(d.recover);
					Assert::AreEqual(0u, run.heldExcessRun);
				}

				// Multi-frame excess (depth 4, target 2): drops exact excess (2) at frame 30 without timing restart.
				const BacklogContext latched4 = makeLatchedContext(4);
				for (int f = 1; f < 30; ++f)
					Assert::IsFalse(policy.EvaluateBacklog(latched4, run).recover);
				const BacklogDecision shed2 = policy.EvaluateBacklog(latched4, run);
				Assert::IsTrue(shed2.recover && shed2.trigger == Trigger::HeldBacklog && !shed2.restartsTiming);
				Assert::AreEqual(size_t{ 2 }, shed2.maxDrop);
			}

			// 3. Original Pathway Protection (originalPathway = true, lowLatency = true): stays completely untouched.
			{
				VpQueueTiming::Options origOpt;
				origOpt.originalPathway = true;
				origOpt.queueTimingFixes = true;
				origOpt.lowLatency = true;
				VpQueueTiming::VpFixedBudgetPolicy original(origOpt);
				BacklogRunState run;
				for (int f = 1; f <= 120; ++f)
				{
					const BacklogDecision d = original.EvaluateBacklog(latched3, run);
					Assert::IsFalse(d.recover, L"Original pathway must stay untouched by low-latency shed");
				}
				Assert::AreEqual(0u, run.heldExcessRun);
			}

			// 4. Edge cases: fileSource=true and queueTimingFixes=false never trigger; transient 1-frame dips never trigger.
			{
				VpQueueTiming::Options opt;
				opt.originalPathway = false;
				opt.queueTimingFixes = true;
				opt.lowLatency = true;
				VpQueueTiming::VpFixedBudgetPolicy policy(opt);
				BacklogRunState run;
				BacklogContext fileCtx = latched3;
				fileCtx.fileSource = true;
				for (int f = 1; f <= 60; ++f)
					Assert::IsFalse(policy.EvaluateBacklog(fileCtx, run).recover);
				Assert::AreEqual(0u, run.heldExcessRun);

				VpQueueTiming::Options noFixOpt{ false, false, true };
				VpQueueTiming::VpFixedBudgetPolicy noFixes(noFixOpt);
				for (int f = 1; f <= 60; ++f)
					Assert::IsFalse(noFixes.EvaluateBacklog(latched3, run).recover);
				Assert::AreEqual(0u, run.heldExcessRun);

				const BacklogContext onTarget = makeLatchedContext(2);
				for (int f = 0; f < 60; ++f)
				{
					Assert::IsFalse(policy.EvaluateBacklog(latched3, run).recover);
					Assert::IsFalse(policy.EvaluateBacklog(onTarget, run).recover);
				}
				Assert::AreEqual(0u, run.heldExcessRun);
			}
		}
	};
}
