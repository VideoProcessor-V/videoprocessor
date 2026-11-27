// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace RenderAhead
{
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
		const double saving = frame.ditherMsOwn > 0.0 && frame.ditherMsExternal > 0.0 ?
			frame.ditherMsOwn - frame.ditherMsExternal : 0.0;
		const GateCosts extra = ExtraCosts(extraCostOwn.Current(), extraCostExternal.Current(), saving,
			g.l1Available);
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
			const bool degraded = gate.Level() > 0;
			const bool extraMeasured = extraCostOwn.Measured() || extraCostExternal.Measured();
			const bool extraKnown = extraCostOwn.Known() || extraCostExternal.Known();
			result.probing = degraded && !extraKnown;
			const bool measured = newFrameCost.Count() >= 10 &&
				(frame.maxExtras == 0 || extraMeasured || degraded);
			if (measured || frame.late)
			{
				if (!measured)
					g.costs = GateCosts();
				result.change = gate.Update(now, g, frame.late);
				result.evaluated = true;
			}
		}
		result.level = gate.Level();
		l1 = g.l1Available && result.level >= 1 && result.level < HoldLevel(frame.maxExtras);
		return result;
	}
}
