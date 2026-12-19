// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

namespace RenderAhead
{
	BudgetDecision FitDelayBudget(double sourcePeriod, double displayPeriod, size_t queueFrames, bool creditOn,
		size_t floorFrames, FloorPolicy policy, size_t capacity)
	{
		BudgetDecision d;
		d.floorFrames = floorFrames;
		d.queueFrames = queueFrames;
		const double lead = PlannedLead(sourcePeriod, displayPeriod);
		d.leadMs = lead * 1000.0;
		d.budgetMs = sourcePeriod > 0.0 ? static_cast<double>(queueFrames) * sourcePeriod * 1000.0 : 0.0;
		d.totalMs = d.budgetMs;
		d.realTotalMs = d.totalMs;
		if (!(lead > 0.0) || !(sourcePeriod > 0.0) || !std::isfinite(lead / sourcePeriod))
			return d;
		constexpr double kSlackMs = 0.5;   // timestamp rounding
		const double wantedD = std::ceil(lead / sourcePeriod - 1e-9);
		const size_t maxWanted = queueFrames > kBudgetMinQueued ? queueFrames - kBudgetMinQueued + 1 : 1;
		const size_t wanted = wantedD >= static_cast<double>(maxWanted) ? maxWanted : static_cast<size_t>(wantedD);
		if (creditOn && queueFrames >= wanted + kBudgetMinQueued)
		{
			// The floor the queue keeps (CombineQueueTarget: never above the target, except RaiseQueue, which is never above
			// the capacity when it is known and never below today's capped floor; audit S1).
			const size_t cappedFloor = (std::min)(floorFrames, queueFrames);
			const size_t raisedFloor = capacity > 0 ? (std::min)(floorFrames, capacity) : floorFrames;
			const size_t floorKept = policy == FloorPolicy::RaiseQueue ? (std::max)(cappedFloor, raisedFloor) : cappedFloor;
			if (floorKept > queueFrames)
				d.raisedQueueFrames = floorKept;
			size_t credit = wanted;
			if (floorKept > queueFrames - wanted)
			{
				d.floorCompetes = true;
				if (policy == FloorPolicy::FloorWins)
					credit = queueFrames - (std::max)(floorKept, kBudgetMinQueued);   // what the floor leaves
			}
			if (credit < wanted)
			{
				// FloorWins: the frames left do not cover the lead.
				d.creditFrames = 0;
				d.totalMs = d.budgetMs + d.leadMs;
				d.realTotalMs = d.totalMs;
				d.fits = false;
				d.reason = "the analysis floor keeps the frames the lead needs";
				return d;
			}
			d.creditFrames = credit;
			d.totalMs = (static_cast<double>(queueFrames - credit) * sourcePeriod + lead) * 1000.0;
			d.realTotalMs = (static_cast<double>((std::max)(queueFrames - credit, floorKept)) * sourcePeriod + lead) * 1000.0;
			d.fits = d.totalMs <= d.budgetMs + kSlackMs;
			d.reason = d.fits ? "the queue gives the lead back" : "the lead exceeds the frames given back";
			return d;
		}
		d.totalMs = d.budgetMs + d.leadMs;
		d.realTotalMs = d.totalMs;
		d.fits = false;
		d.reason = !creditOn ? "the lead would add delay (render_ahead_queue_credit off)" :
			"the queue is too short to give the lead back";
		return d;
	}

	void CreditLatch::Reset()
	{
		frames = 0;
		ratio = 0.0;
		brokenSince = -1.0;
	}

	size_t CreditLatch::Commit(double lead, double sourcePeriod, double cadenceRatio)
	{
		return CommitFrames(CreditFrames(lead, sourcePeriod), cadenceRatio);
	}

	size_t CreditLatch::CommitFrames(size_t wanted, double cadenceRatio)
	{
		brokenSince = -1.0;
		if (frames == 0 || std::abs(cadenceRatio - ratio) > kCadenceChange)
		{
			frames = wanted;
			ratio = cadenceRatio;
		}
		return frames;
	}

	size_t CreditLatch::Break(double now)
	{
		if (frames == 0)
			return 0;
		if (brokenSince < 0.0)
			brokenSince = now;
		else if (now - brokenSince >= kReleaseSeconds)
			Reset();
		return frames;
	}

	float ShiftFor(const FrameInput& in, double delta)
	{
		const double tolerance = PhaseTolerance(in);
		if (!(delta > tolerance))
			return 0.0f;
		if (in.evenCycle > 0)
		{
			// Delta 10: an even cadence's extras sit at the exact phases k/N; a phase
			// within the tolerance below k/N is still k (the same tolerance in k).
			const double toleranceK = (std::min)(0.49, (std::max)(1e-6, tolerance * in.evenCycle));
			const double k = std::floor(delta * in.evenCycle + toleranceK);
			if (!(k >= 1.0))
				return 0.0f;
			return static_cast<float>(in.strength * (std::min)(k, static_cast<double>(in.evenCycle - 1)) / in.evenCycle);
		}
		return static_cast<float>(in.strength * (std::min)(delta, 1.0));
	}

	void AssignIntervals(FramePlan& plan)
	{
		int run = 0;
		plan.rendered = 0;
		for (Slot& slot : plan.slots)
		{
			if (slot.render)
			{
				slot.interval = 1 + run;
				run = 0;
				++plan.rendered;
			}
			else
			{
				slot.interval = 0;
				++run;
			}
		}
		plan.nextInterval = 1 + run;
	}

	bool IntervalsFit(const FramePlan& plan)
	{
		if (plan.nextInterval > kMaxSyncInterval)
			return false;
		for (const Slot& slot : plan.slots)
			if (slot.render && slot.interval > kMaxSyncInterval)
				return false;
		return true;
	}

	FramePlan PlanFrame(const FrameInput& in)
	{
		FramePlan plan;
		if (!(in.sourcePeriod > 0.0) || !(in.displayPeriod > 0.0) || !std::isfinite(in.firstVsync) ||
			!std::isfinite(in.filmTime))
			return plan;
		plan.valid = true;
		const double tolerance = PhaseTolerance(in);
		plan.phi0 = Phase(in, in.firstVsync);
		if (plan.phi0 < 0.0 && plan.phi0 > -tolerance)
			plan.phi0 = 0.0;   // within the tolerance of 0: A's own time (H2)
		// A owns refreshes while the phase is below 1; at most its extras, the restart
		// lead's refreshes and DXGI's longest run of holds (a long restart lead is shown
		// as holds and re-rendered A's at most, all on A: B then continues the chain).
		constexpr int kMaxLeadRefreshes = 16;
		const double leadRatio = (in.lead > 0.0 && std::isfinite(in.lead)) ? (in.lead / in.displayPeriod) : 0.0;
		const int leadRefreshes = !(leadRatio > 0.0) ? 0 :
			(!std::isfinite(leadRatio) || leadRatio >= static_cast<double>(kMaxLeadRefreshes)) ? kMaxLeadRefreshes :
			static_cast<int>(std::ceil(leadRatio - 1e-6));
		const int ownedCap = (std::max)(1, in.maxExtras + 1 + (kMaxSyncInterval - 1) + leadRefreshes);
		int refreshes = 1;
		while (refreshes < ownedCap &&
			Phase(in, in.firstVsync + refreshes * in.displayPeriod) < 1.0 - tolerance)
			++refreshes;
		plan.refreshes = refreshes;
		for (int k = 1; k < refreshes; ++k)
		{
			Slot slot;
			slot.vsync = in.firstVsync + k * in.displayPeriod;
			slot.delta = (std::max)(0.0, (std::min)(Phase(in, slot.vsync), std::nextafter(1.0, 0.0)));
			slot.shift = ShiftFor(in, Phase(in, slot.vsync));
			slot.render = slot.shift > 0.0f && in.strength > 0.0;
			plan.slots.push_back(slot);
		}
		// The extras the cap allows (the earliest render slots keep their place).
		int renderSlots = 0;
		for (Slot& slot : plan.slots)
			if (slot.render && ++renderSlots > in.maxExtras)
				slot.render = false;
		AssignIntervals(plan);
		// Too many holds in a row (a long lead at a restart): the present after them
		// would need an interval above DXGI's, so A is presented again there (at its
		// slot's shift, 0 before A's time).
		{
			int run = 0;
			for (Slot& slot : plan.slots)
			{
				if (slot.render) { run = 0; continue; }
				if (run + 1 > kMaxSyncInterval - 1) { slot.render = true; run = 0; }
				else ++run;
			}
			AssignIntervals(plan);
		}
		// The drops: smallest s*delta first (earliest on a tie), one at a time, each
		// only when every interval still fits.
		for (int d = 0; d < in.dropExtras; ++d)
		{
			int best = -1;
			for (size_t i = 0; i < plan.slots.size(); ++i)
			{
				Slot& slot = plan.slots[i];
				if (!slot.render || !(slot.shift > 0.0f))
					continue;
				slot.render = false;
				AssignIntervals(plan);
				const bool fits = IntervalsFit(plan);
				slot.render = true;
				AssignIntervals(plan);
				if (fits && (best < 0 || slot.shift < plan.slots[static_cast<size_t>(best)].shift))
					best = static_cast<int>(i);
			}
			if (best < 0)
				break;
			plan.slots[static_cast<size_t>(best)].render = false;
			plan.slots[static_cast<size_t>(best)].dropped = true;
			++plan.dropped;
			AssignIntervals(plan);
		}
		plan.nextFirstVsync = in.firstVsync + refreshes * in.displayPeriod;
		return plan;
	}

	void Schedule::Reset()
	{
		active = false;
		nextVsync = 0.0;
		lateDrops = 0;
		reanchorPending = false;
		pending.clear();
		anchored = false;
		anchorLatency = 0.0;
		tooLateSince = -1.0;
		haveLastFilm = false;
		lastFilm = 0.0;
		arrivalJitter = 0.0;
	}

	double Schedule::AnchorLatency(bool restart, double firstVsync, double filmTime, double withoutLead)
	{
		if (restart || !anchored)
		{
			anchorLatency = firstVsync - filmTime - (std::max)(0.0, withoutLead);
			anchored = true;
			tooLateSince = -1.0;
		}
		return anchorLatency;
	}

	bool Schedule::AnchorTooLate(double firstVsync, double filmTime, double lead, double sourcePeriod)
	{
		if (!anchored || !(sourcePeriod > 0.0) || !std::isfinite(firstVsync) || !std::isfinite(filmTime))
		{
			tooLateSince = -1.0;
			return false;
		}
		const double phi0 = (firstVsync - filmTime - anchorLatency - lead) / sourcePeriod;
		if (!(phi0 < -(std::max)(0.0, lead) / sourcePeriod - kAnchorLateMarginPeriods))
		{
			tooLateSince = -1.0;
			return false;
		}
		if (tooLateSince < 0.0)
		{
			tooLateSince = filmTime;
			return false;
		}
		if (filmTime - tooLateSince < kAnchorLateSeconds)
			return false;
		tooLateSince = -1.0;
		++anchorsLowered;
		return true;
	}

	double Schedule::NoteArrival(double filmTime, double sourcePeriod)
	{
		if (haveLastFilm && sourcePeriod > 0.0 && std::isfinite(filmTime))
		{
			const double step = std::abs(filmTime - lastFilm - sourcePeriod);
			if (step < 0.5 * sourcePeriod)
				arrivalJitter = (std::max)(step, arrivalJitter * kJitterDecay);
		}
		lastFilm = filmTime;
		haveLastFilm = std::isfinite(filmTime);
		return arrivalJitter;
	}

	double Schedule::FirstVsync(double earliest, double displayPeriod, double gridVsync, bool& restart, bool& behind,
		double maxAhead) const
	{
		const bool tooFarAhead = active && maxAhead > 0.0 && nextVsync > earliest + maxAhead;
		restart = !active || !(nextVsync >= earliest - 0.25 * displayPeriod) || tooFarAhead;
		behind = active && restart && !tooFarAhead;
		if (!restart)
			return nextVsync;
		if (gridVsync > 0.0 && displayPeriod > 0.0)
		{
			const double k = std::ceil((earliest - gridVsync) / displayPeriod - 1e-6);
			return gridVsync + k * displayPeriod;
		}
		return earliest;
	}

	void Schedule::Commit(double nextFirstVsync, const std::vector<std::pair<uint32_t, double>>& planned)
	{
		// A new anchor (the chain was not active): its first observation re-anchors
		// only (bug hunt 05 M2).
		if (!active)
			reanchorPending = true;
		active = true;
		nextVsync = nextFirstVsync;
		for (const auto& p : planned)
			pending.push_back(p);
		while (pending.size() > 64)
			pending.pop_front();
	}

	bool Schedule::Observe(uint32_t presentId, double actual, double displayPeriod)
	{
		bool late = false;
		while (!pending.empty() && static_cast<int32_t>(presentId - pending.front().first) > 0)
			pending.pop_front();
		if (!pending.empty() && pending.front().first == presentId)
		{
			const double planned = pending.front().second;
			pending.pop_front();
			const double error = actual - planned;
			lastObservedId = presentId;
			lastObservedError = displayPeriod > 0.0 ? error / displayPeriod : 0.0;
			++observedCount;
			const bool reanchor = reanchorPending;
			reanchorPending = false;
			if (error > 0.5 * displayPeriod)
			{
				if (reanchor)
					++reanchors;
				else
				{
					late = true;
					lateDrops = 1;
				}
				const double refreshes = std::round(error / displayPeriod);
				nextVsync += refreshes * displayPeriod;
				for (auto& p : pending)
					p.second += refreshes * displayPeriod;
			}
			else if (error < -0.5 * displayPeriod)
			{
				// Shown earlier than planned: the chain ran ahead of the screen (a
				// FIFO present shows at the first free refresh, so it is never early
				// on a true plan). The chain moves back by the difference - not late.
				// Before, only lateness moved it and the plan stayed ahead for good
				// (render-ahead follow-up 2026-10-17).
				const double refreshes = std::round(-error / displayPeriod);
				nextVsync -= refreshes * displayPeriod;
				for (auto& p : pending)
					p.second -= refreshes * displayPeriod;
				++earlyCorrections;
			}
		}
		return late;
	}

	bool Schedule::NoteLate(int refreshes, double displayPeriod)
	{
		if (refreshes <= 0 || !(displayPeriod > 0.0))
			return false;
		const bool reanchor = reanchorPending;
		reanchorPending = false;
		if (reanchor)
			++reanchors;
		else
			lateDrops = 1;
		nextVsync += refreshes * displayPeriod;
		for (auto& p : pending)
			p.second += refreshes * displayPeriod;
		return !reanchor;
	}

	int Schedule::TakeLateDrops()
	{
		const int drops = lateDrops;
		lateDrops = 0;
		return drops;
	}
	void CostWindow::Reset()
	{
		samples.clear();
		p95Valid = false;
		p95Cached = 0.0;
	}

	void CostWindow::Add(double now, double ms)
	{
		if (!(ms >= 0.0) || !std::isfinite(ms))
			return;
		samples.push_back(std::make_pair(now, ms));
		Trim(now);
		while (samples.size() > kCapacity)
			samples.pop_front();
		p95Valid = false;
	}

	void CostWindow::Trim(double now)
	{
		bool popped = false;
		while (!samples.empty() && samples.front().first < now - kWindowSeconds)
		{
			samples.pop_front();
			popped = true;
		}
		if (popped)
			p95Valid = false;
	}

	double CostWindow::P95() const
	{
		if (samples.empty())
			return 0.0;
		if (p95Valid)
			return p95Cached;
		std::vector<double> values;
		values.reserve(samples.size());
		for (const auto& s : samples)
			values.push_back(s.second);
		// core/RobustStats.h (ND06): the nearest-rank percentile, sorted[ceil(0.95 n) - 1].
		p95Cached = RobustStats::Quantile(std::move(values), 0.95, RobustStats::RankRule::NearestRank);
		p95Valid = true;
		++quantileEvaluations;
		return p95Cached;
	}

	GateChange Gate::SyncFromArbiter(int targetLevel, int maxExtras, const char* why)
	{
		GateChange change;
		const int clamped = (std::max)(0, (std::min)(targetLevel, HoldLevel(maxExtras)));
		change.from = level;
		level = clamped;
		overSince = -1.0;
		underSince = -1.0;
		change.to = level;
		change.changed = change.to != change.from;
		change.why = change.changed && why ? why : "";
		return change;
	}

	bool Presenter::SetOriginalPathway(bool on, double now)
	{
		const bool entering = on && !originalPathway;
		originalPathway = false;   // the hand-over runs ungated
		if (on)
			spareSlotMs.store(0.0, std::memory_order_release);
		if (entering)
		{
			Break(now);
			ResetGate();
			overloadArbiterConnected = false;
			overloadExtrasAllowed = true;
			extrasConfiguredForArbiter = false;
		}
		originalPathway = on;
		return entering;
	}

	void Presenter::SyncOverloadState(bool connected, bool extrasAllowed)
	{
		overloadArbiterConnected = connected;
		overloadExtrasAllowed = !connected || extrasAllowed;
	}

	PresenterGateResult Presenter::UpdateGateActive(double now, const PresenterGateFrame& frame)
	{
		extrasConfiguredForArbiter = frame.maxExtras > 0;
		newFrameCost.Trim(now);
		extraCostOwn.Trim(now);
		extraCostExternal.Trim(now);
		estimateCost.Trim(now);
		PresenterGateResult result;
		GateInput& g = result.input;
		g.sourcePeriod = frame.sourcePeriod;
		g.displayPeriod = frame.displayPeriod;
		g.utilisation = frame.utilisation;
		// The frame latency the VP-owned chain was made with (bug hunt 05 M6: today's 2
		// without extras or in low latency).
		g.queueDepth = frame.vpOwnedChain ? static_cast<int>(chainDepth.latency) : 2;
		g.l1Available = frame.l1Available;
		g.costs.newFrameMs = newFrameCost.P95();
		g.costs.estimateMs = estimateCost.Current();
		g.costs.spareSlotMs = spareSlotMs.load(std::memory_order_acquire);
		// X per vector mode, each level priced with its own (M7). A degraded level renders
		// fewer extras (none at hold), so their windows empty: the last p95 measured
		// stands for them (KnownCost, 30 s), and with none known the ladder probes one
		// step up with the extra's cost unknown.
		const double ownCurrent = extraCostOwn.Current();
		const double extCurrent = extraCostExternal.Current();
		if (ownCurrent > 0.0 && extCurrent > 0.0 &&
			(extraCostOwn.Measured() || !(latchedOwnSavingBaselineNewFrameMs > 0.0)))
		{
			latchedOwnSavingMs = (std::max)(0.0, ownCurrent - extCurrent);
			if (g.costs.newFrameMs > 0.0)
				latchedOwnSavingBaselineNewFrameMs = g.costs.newFrameMs;
		}
		else if (!extraCostOwn.Known() && latchedOwnSavingMs > 0.0)
		{
			const double requiredDropMs = Gate::kUpMargin * 1000.0 * frame.sourcePeriod;
			if (requiredDropMs > 0.0 && latchedOwnSavingBaselineNewFrameMs > 0.0 &&
				g.costs.newFrameMs > 0.0 &&
				g.costs.newFrameMs <= latchedOwnSavingBaselineNewFrameMs - requiredDropMs)
			{
				latchedOwnSavingMs = 0.0;
				latchedOwnSavingBaselineNewFrameMs = 0.0;
			}
		}
		const double ditherSaving = frame.ditherMsOwn > 0.0 && frame.ditherMsExternal > 0.0 ?
			(std::max)(0.0, frame.ditherMsOwn - frame.ditherMsExternal) : 0.0;
		const double saving = (std::max)(ditherSaving, latchedOwnSavingMs);
		const GateCosts extra = ExtraCosts(ownCurrent, extCurrent, saving, g.l1Available);
		g.costs.extraMs = extra.extraMs;
		g.costs.extraCheaperMs = extra.extraCheaperMs;
		if (overloadArbiterConnected)
		{
			// AG-code / GEM-182: SkeletonModule's OverloadArbiter is the sole overload controller (IC-2 R7).
			// Do not run Gate::Update's second budget timer on the shared signal.
			const int target = overloadExtrasAllowed ? 0 : HoldLevel(frame.maxExtras);
			const char* why = overloadExtrasAllowed ? "overload arbiter: extras allowed" : "overload arbiter: extras stepped down";
			result.change = gate.SyncFromArbiter(target, frame.maxExtras, why);
			result.evaluated = true;
			result.probing = false;
		}
		else
		{
			const int holdLvl = HoldLevel(frame.maxExtras);
			const bool degraded = gate.Level() > 0;
			const bool extraMeasured = extraCostOwn.Measured() || extraCostExternal.Measured();
			bool extraKnown = extraCostOwn.Known() || extraCostExternal.Known();
			if (!extraKnown && frame.maxExtras > 0 && gate.Level() >= holdLvl && failedProbeExtraMs > 0.0)
			{
				const double requiredDropMs = Gate::kUpMargin * 1000.0 * frame.sourcePeriod;
				if (!(requiredDropMs > 0.0) || g.costs.newFrameMs > holdBaselineNewFrameMs - requiredDropMs)
				{
					g.costs.extraMs = failedProbeExtraMs;
					g.costs.extraCheaperMs = g.l1Available ? failedProbeExtraCheaperMs : 0.0;
					if (!(g.costs.estimateMs > 0.0))
						g.costs.estimateMs = failedProbeEstimateMs;
					extraKnown = true;
				}
				else
				{
					failedProbeExtraMs = 0.0;
					failedProbeExtraCheaperMs = 0.0;
					failedProbeEstimateMs = 0.0;
					holdBaselineNewFrameMs = 0.0;
				}
			}
			result.probing = degraded && !extraKnown;
			const bool measured = newFrameCost.Count() >= 10 &&
				(frame.maxExtras == 0 || extraMeasured || degraded);
			if (measured || frame.late)
			{
				if (!measured)
					g.costs = GateCosts();
				result.change = gate.Update(now, g, frame.late);
				result.evaluated = true;
				if (result.change.changed && result.change.to > result.change.from &&
					frame.maxExtras > 0 && result.change.to >= holdLvl &&
					(extra.extraMs > 0.0 || extra.extraCheaperMs > 0.0 || failedProbeExtraMs > 0.0))
				{
					if (extra.extraMs > 0.0)
						failedProbeExtraMs = extra.extraMs;
					if (extra.extraCheaperMs > 0.0)
						failedProbeExtraCheaperMs = extra.extraCheaperMs;
					if (g.costs.estimateMs > 0.0)
						failedProbeEstimateMs = g.costs.estimateMs;
					if (g.costs.newFrameMs > 0.0)
						holdBaselineNewFrameMs = g.costs.newFrameMs;
				}
			}
			if (gate.Level() == 0 && extraMeasured)
			{
				failedProbeExtraMs = 0.0;
				failedProbeExtraCheaperMs = 0.0;
				failedProbeEstimateMs = 0.0;
				holdBaselineNewFrameMs = 0.0;
				if (extraCostOwn.Measured() && !(ownCurrent > 0.0 && extCurrent > 0.0))
				{
					latchedOwnSavingMs = 0.0;
					latchedOwnSavingBaselineNewFrameMs = 0.0;
				}
			}
		}
		result.level = gate.Level();
		l1 = g.l1Available && result.level >= 1 && result.level < HoldLevel(frame.maxExtras);
		return result;
	}

	void KnownCost::Reset()
	{
		window.Reset();
		knownMs = 0.0;
		knownAt = 0.0;
	}

	void KnownCost::Trim(double now)
	{
		window.Trim(now);
		if (Measured())
		{
			knownMs = window.P95();
			knownAt = now;
		}
		else if (knownMs > 0.0 && now - knownAt > kHoldSeconds)
			knownMs = 0.0;
	}

	double KnownCost::Current() const
	{
		return Measured() ? window.P95() : knownMs;
	}

	GateCosts ExtraCosts(double ownMs, double externalMs, double savingMs, bool l1Available)
	{
		GateCosts c;
		const double saving = savingMs > 0.0 && std::isfinite(savingMs) ? savingMs : 0.0;
		if (!l1Available)
		{
			// One mode for every level (dither_vectors not own): the dearer of what was timed.
			c.extraMs = (std::max)(ownMs, externalMs);
			return c;
		}
		c.extraMs = ownMs > 0.0 ? ownMs : externalMs > 0.0 ? externalMs + saving : 0.0;
		c.extraCheaperMs = externalMs > 0.0 ? externalMs : ownMs > 0.0 ? (std::max)(0.0, ownMs - saving) : 0.0;
		return c;
	}

	double FrameCostMs(const GateInput& in, int level)
	{
		const double ratio = in.sourcePeriod / in.displayPeriod;
		const double extras = ExtrasPerFrame(ratio, DropsAt(level));
		const double x = level >= 1 && in.costs.extraCheaperMs > 0.0 ? (std::min)(in.costs.extraMs, in.costs.extraCheaperMs) :
			in.costs.extraMs;
		return in.costs.newFrameMs + (extras > 0.0 ? in.costs.estimateMs : 0.0) + extras * x + in.costs.spareSlotMs;
	}

	bool Fits(const GateInput& in, int level, double utilisation)
	{
		if (!(in.sourcePeriod > 0.0) || !(in.displayPeriod > 0.0))
			return false;
		const double ratio = in.sourcePeriod / in.displayPeriod;
		if (FrameCostMs(in, level) + in.marginMs > utilisation * 1000.0 * in.sourcePeriod)
			return false;
		const int n = MaxExtrasPerFrame(ratio, DropsAt(level));
		const double x = level >= 1 && in.costs.extraCheaperMs > 0.0 ? (std::min)(in.costs.extraMs, in.costs.extraCheaperMs) :
			in.costs.extraMs;
		return in.costs.newFrameMs + x * n <= (n + in.queueDepth - 1) * 1000.0 * in.displayPeriod;
	}

	void Gate::Reset()
	{
		level = 0;
		overSince = -1.0;
		underSince = -1.0;
		lastDown = -1e9;
	}

	int Gate::Down(int level, bool l1Available, int maxExtras)
	{
		int next = level + 1;
		if (next == 1 && !l1Available) next = 2;
		return (std::min)(next, HoldLevel(maxExtras));
	}

	int Gate::Up(int level, bool l1Available)
	{
		int next = level - 1;
		if (next == 1 && !l1Available) next = 0;
		return (std::max)(0, next);
	}

	GateChange Gate::Update(double now, const GateInput& in, bool lateFrame)
	{
		GateChange change;
		const double ratio = in.displayPeriod > 0.0 ? in.sourcePeriod / in.displayPeriod : 0.0;
		const int maxExtras = MaxExtras(ratio);
		// The cadence changed: the same hold at the new cadence, not a step down (bug
		// hunt 05 L1: it set lastDown, delaying recovery by 10 s, and logged a change
		// with no reason).
		if (level > HoldLevel(maxExtras))
			level = HoldLevel(maxExtras);
		change.from = level;
		const bool over = !Fits(in, level, in.utilisation);
		if (lateFrame && level < HoldLevel(maxExtras))
		{
			level = Down(level, in.l1Available, maxExtras);
			change.why = "late frame";
		}
		else if (over && level < HoldLevel(maxExtras))
		{
			if (overSince < 0.0) overSince = now;
			if (now - overSince >= kDownSeconds)
			{
				level = Down(level, in.l1Available, maxExtras);
				change.why = "over budget for 2 s";
			}
		}
		else
			overSince = -1.0;
		if (level != change.from)
		{
			lastDown = now;
			overSince = -1.0;
			underSince = -1.0;
		}
		else if (level > 0 && Fits(in, Up(level, in.l1Available), in.utilisation - kUpMargin))
		{
			if (underSince < 0.0) underSince = now;
			if (now - underSince >= kUpSeconds && now - lastDown >= kUpAfterDownSeconds)
			{
				level = Up(level, in.l1Available);
				underSince = -1.0;
				change.why = "under budget for 5 s";
			}
		}
		else
			underSince = -1.0;
		change.to = level;
		change.changed = change.to != change.from;
		return change;
	}

	bool SustainedLateness::Note(double now)
	{
		while (!times.empty() && now - times.front() > kWindowSeconds)
			times.pop_front();
		times.push_back(now);
		if (times.size() < kCount)
			return false;
		times.clear();
		return true;
	}

	bool GateEpoch::Changed(uint64_t generation, double cadenceRatio)
	{
		const bool changed = !valid || generation != currentGeneration ||
			!(std::abs(cadenceRatio - currentRatio) <= kCadenceChange);
		valid = true;
		currentGeneration = generation;
		if (changed)
			currentRatio = cadenceRatio;
		return changed;
	}

	std::string LevelName(int level, int maxExtras)
	{
		if (level <= 0) return "full";
		if (level >= HoldLevel(maxExtras)) return "hold";
		if (level == 1) return "L1 (de-judder vectors for the sigma-delta)";
		return "drop " + std::to_string(DropsAt(level)) + " extra(s) per frame";
	}

	std::string Presenter::FloorReport(const BudgetDecision& d, FloorPolicy policy)
	{
		if (!d.floorCompetes)
			return std::string();
		char line[240];
		if (policy == FloorPolicy::FloorWins)
			snprintf(line, sizeof(line), "the analysis floor (%zu frames) wins: render-ahead's credit is vetoed, "
				"its %.0f ms lead does not fit", d.floorFrames, d.leadMs);
		else if (policy == FloorPolicy::RaiseQueue && d.raisedQueueFrames > 0)
			snprintf(line, sizeof(line), "the analysis floor (%zu frames) raises the queue above the desired %zu frames: "
				"the real delay is %.0f ms, not %.0f ms (%.0f ms budget)", d.floorFrames, d.queueFrames, d.realTotalMs,
				d.totalMs, d.budgetMs);
		else
			snprintf(line, sizeof(line), "the credit wins over the analysis floor (%zu frames): the queue stays at the "
				"floor, so the real delay is %.0f ms, not %.0f ms (%.0f ms budget)", d.floorFrames, d.realTotalMs,
				d.totalMs, d.budgetMs);
		return line;
	}

	void Presenter::ApplyBudgetVeto(bool veto, double now)
	{
		if (veto)
		{
			Break(now);
			credit.Reset();
			creditFrames.store(0, std::memory_order_release);
		}
		else
			epoch.Invalidate();
		budgetVeto = veto;
	}

	bool Presenter::TakeExtraTimerMode(unsigned long long serial, bool lastExternal)
	{
		bool external = lastExternal;
		while (!extraTimerModes.empty() && extraTimerModes.front().first <= serial)
		{
			if (extraTimerModes.front().first == serial)
				external = extraTimerModes.front().second;
			extraTimerModes.pop_front();
		}
		return external;
	}

	void Presenter::NoteExtraTimerMode(unsigned long long serial, bool external)
	{
		extraTimerModes.emplace_back(serial, external);
		while (extraTimerModes.size() > 64)
			extraTimerModes.pop_front();
	}

	void Presenter::Commit(const PresenterCommit& c, const std::vector<std::pair<uint32_t, double>>& plannedIds)
	{
		schedule.Commit(c.nextFirstVsync, plannedIds);
		if (c.lateRefreshes > 0)
			openLoopLate = schedule.NoteLate(c.lateRefreshes, c.displayPeriod);
		mainInterval = c.nextInterval;
		expectedPresent = c.expectedPresent;
		committed = true;
		if (c.storeCredit)
			creditFrames.store(c.queueCredit ? credit.CommitFrames(budgetCredit, c.cadenceRatio) : 0,
				std::memory_order_release);
	}

	void Presenter::PublishEstimatedLead(bool targetTimingKnown)
	{
		estimatedLeadMs.store(committed && !targetTimingKnown && displayRate.openLoop ? targetLeadMs : 0.0,
			std::memory_order_relaxed);
	}

	void Presenter::NoteIdsSwapchain(const void* swapchain)
	{
		if (idsSwapchain != swapchain)
		{
			extraIds.clear();
			mainRefresh.clear();
			presentIntervals.clear();
			expectedPresent = 0;
			idsSwapchain = swapchain;
		}
	}

	void Presenter::ClearPresentIds()
	{
		extraIds.clear();
		mainRefresh.clear();
		presentIntervals.clear();
		expectedPresent = 0;
		idsSwapchain = nullptr;
	}

	void Presenter::NoteExtraPresent(uint32_t presentId)
	{
		extraIds.push_back(presentId);
		if (extraIds.size() > 256)
			extraIds.pop_front();
	}

	void Presenter::NoteMainRefresh(uint32_t presentId, uint32_t refresh)
	{
		mainRefresh.emplace_back(presentId, refresh);
		if (mainRefresh.size() > 64)
			mainRefresh.pop_front();
	}

	void Presenter::NoteStatisticsPresent(uint32_t presentId, uint32_t refresh)
	{
		if (std::find(extraIds.begin(), extraIds.end(), presentId) == extraIds.end() &&
			(mainRefresh.empty() || mainRefresh.back().first != presentId))
			NoteMainRefresh(presentId, refresh);
	}

	void Presenter::NotePresentInterval(uint32_t presentId, int interval, size_t keep)
	{
		presentIntervals.emplace_back(presentId, interval);
		if (keep > 0)
			while (presentIntervals.size() > keep)
				presentIntervals.pop_front();
	}

	void Presenter::NoteObservation()
	{
		if (schedule.ObservedCount() == observedSeen)
			return;
		observedSeen = schedule.ObservedCount();
		const uint32_t id = schedule.LastObservedId();
		const auto known = std::find_if(presentIntervals.begin(), presentIntervals.end(),
			[id](const std::pair<uint32_t, int>& p) { return p.first == id; });
		if (known != presentIntervals.end())
		{
			const int kind = known->second > 1 ? 1 : 0;
			const double e = schedule.LastObservedError();
			shownError[kind] += e;
			++shownCount[kind];
			if (std::abs(e) <= 0.5) ++shownOnTime[kind];
		}
	}
}
