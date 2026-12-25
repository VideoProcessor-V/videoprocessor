// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include <VP-V/modules/output/presentation/OpenLoopDisplayRate.h>
#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/RobustStats.h>

// Render-ahead (docs/VP-render-ahead-design.md, owner's top priority 2026-10-17):
// the de-judder's processing cost follows the source frame, as in madVR, not the
// display refresh. With `render_ahead` on, a source frame A's extras are planned
// from the film clock and queued straight after A (FIFO back-pressure, no vblank
// waits), so the next frame B renders while A and its extras are on screen.
//
// Pure logic (no GPU, no clock): the renderer's rules are unit-tested without one.
// Times are seconds on one clock (QPC). Nothing here fixes a rate, a cadence or a
// resolution: everything derives from the measured source period P_s and the
// measured display period P_d (owner [[vp-general-not-fixed]]).
//
// DXGI sync interval: a present made with SyncInterval n is shown no sooner than
// n vblanks after the previous present was shown, so the picture before it stays
// n refreshes. A refresh A owns but does not render (a hold) therefore adds one
// to the interval of the next present - the next extra, or B's own present.
namespace RenderAhead
{
	constexpr int kMaxSyncInterval = 4;     // DXGI's limit for SyncInterval
	constexpr int kMinBuffers = 3;          // today's VP-owned flip chain
	constexpr int kMaxBuffers = 6;          // design: ceil(max ratio) + 2, capped at 6
	constexpr unsigned kQueuedFrameLatency = 3;   // SetMaximumFrameLatency in this mode (today 2)
	constexpr double kTolerance = 0.05;     // refreshes, as DejudderPolicy's cadence tolerance

	// VP-owned swapchain buffers in render-ahead mode: ceil(refreshes per source
	// frame) + 2 (the front buffer and one being rendered), at least today's 3 and at
	// most 6. An unknown ratio (rates not measured when the chain is made) takes 6.
	inline int SwapchainBuffers(double ratio)
	{
		if (!(ratio > 0.0) || !std::isfinite(ratio))
			return kMaxBuffers;
		const int wanted = static_cast<int>(std::ceil(ratio - kTolerance)) + 2;
		return (std::min)(kMaxBuffers, (std::max)(kMinBuffers, wanted));
	}

	// The most extras a source frame may own at this ratio (as
	// DejudderPolicy::MaxExtras: the refreshes it owns minus its own).
	inline int MaxExtras(double ratio)
	{
		if (!(ratio > 1.0) || !std::isfinite(ratio))
			return 0;
		const int owned = static_cast<int>(std::ceil(ratio - kTolerance));
		return (std::min)((std::max)(owned - 1, 0), 15);
	}

	// The planned lead (design step 7): the display time the queued extras occupy
	// beyond A's own refresh, so B renders while they are shown. Added to the
	// presentation target (audio) and, with render_ahead_queue_credit, taken back
	// from the input queue.
	inline double PlannedLead(double sourcePeriod, double displayPeriod)
	{
		if (!(sourcePeriod > 0.0) || !(displayPeriod > 0.0))
			return 0.0;
		return MaxExtras(sourcePeriod / displayPeriod) * displayPeriod;
	}

	// render_ahead_queue_credit: whole source frames the queue may give back for the
	// lead - floor(lead / P_s), only the latency the queued extras really add (bug hunt
	// 05 M4: ceil returned a whole frame for a smaller lead, 41.7 ms for 33 ms at 24/60,
	// and cut the queue's jitter margin below render_ahead off's).
	inline size_t CreditFrames(double lead, double sourcePeriod)
	{
		if (!(lead > 0.0) || !(sourcePeriod > 0.0) || !std::isfinite(lead / sourcePeriod))
			return 0;
		return static_cast<size_t>(std::floor(lead / sourcePeriod + 1e-9));
	}

	// The credit against a queue target: never below 2 queued frames (B must still be
	// queued when A renders).
	inline size_t QueueCredit(double lead, double sourcePeriod, size_t desiredDepth)
	{
		if (desiredDepth <= 2)
			return 0;
		return (std::min)(CreditFrames(lead, sourcePeriod), desiredDepth - 2);
	}

	// r6 fix 4 (2026-10-24, look-ahead inventory item 41): render-ahead must fit INSIDE the fixed
	// delay budget - the queue target's own delay (target frames x P_s; target_latency_ms already
	// sets that target). The queued extras add PlannedLead; it may run only when the queue gives
	// that time back (render_ahead_queue_credit) without the queue dropping below kBudgetMinQueued
	// frames (A shown, B queued and converted, one spare: as Pulldown::kLockedQueuePairFrames).
	// The credit is the fewest whole frames covering the lead (ceil), so the total never exceeds
	// render_ahead off's; a lead the queue cannot give back keeps render-ahead OFF for the source
	// (shown under "Fallbacks engaged"). No lead (no extras: 50/60p on 60 Hz) always fits.
	constexpr size_t kBudgetMinQueued = 3;

	// P6 rest S1 (TD-readiness audit 93 (a)2): which side gives way when the analysis floor
	// (the frames the queue's look-ahead users keep: the motion depth floor, a declared
	// analysis lead + 2) and the render-ahead credit compete for the same queued frame. The
	// policy is the owner's (parked for the TD planning), so it is an input:
	//  - CreditWins (default, today's decision): the credit is taken as before; the report
	//    says the floor holds the queue above the credit and gives the real delay.
	//  - FloorWins: the credit is only what the floor leaves; a lead it no longer covers
	//    vetoes render-ahead (its fallback says why).
	//  - RaiseQueue (S1 amendment, TD design (a)4/(b)6; for TD on, default off): the credit is
	//    taken as before and the floor is NOT capped at the desired queue, so the queue target
	//    rises above the user's setting (VpQueueRules::CombineQueueTarget, raiseAboveDesired);
	//    the report gives the raised queue and the real delay.
	// The queue keeps the floor (CombineQueueTarget; capped at the desired queue except with
	// RaiseQueue), and the decision is the same as without a floor while the floor is at most
	// kBudgetMinQueued.
	enum class FloorPolicy { CreditWins, FloorWins, RaiseQueue };

	struct BudgetDecision
	{
		bool fits = true;
		size_t creditFrames = 0;   // frames the queue gives back for the lead
		double leadMs = 0.0;
		double budgetMs = 0.0;     // render_ahead off's delay: the queue target
		double totalMs = 0.0;      // with render-ahead: (target - credit) x P_s + lead
		const char* reason = "no lead";
		// The analysis floor (P6 rest S1).
		size_t floorFrames = 0;    // the input
		bool floorCompetes = false;   // the floor took (FloorWins) or kept (CreditWins) a frame of the credit
		double realTotalMs = 0.0;  // the delay with the queue held at the floor: max(target - credit, floor) x P_s + lead
		size_t queueFrames = 0;    // the desired queue (the input)
		size_t raisedQueueFrames = 0;   // RaiseQueue: the queue the floor takes above the desired one (0 = not raised)
	};
	// capacity (P6-rest audit S1): the queue's capacity, 0 = not known (no cap); only RaiseQueue reads it, exactly as
	// VpQueueRules::CombineQueueTarget(..., raiseAboveDesired, capacity) caps the raised target.
	BudgetDecision FitDelayBudget(double sourcePeriod, double displayPeriod, size_t queueFrames, bool creditOn,
		size_t floorFrames, FloorPolicy policy, size_t capacity = 0);
	inline BudgetDecision FitDelayBudget(double sourcePeriod, double displayPeriod, size_t queueFrames, bool creditOn)
	{
		return FitDelayBudget(sourcePeriod, displayPeriod, queueFrames, creditOn, 0, FloorPolicy::CreditWins);
	}

	// The queue credit, latched (bug hunt 05 M4): it stays while render-ahead runs at
	// one cadence, so a single break (a hold, a scene cut) no longer raises the queue
	// target by a frame (a repeat on screen) and lowers it again on the next plan (a
	// surplus frame). It changes with the cadence, and it is returned only once the
	// chain has been broken for kReleaseSeconds, or on Reset (a new generation, a new
	// cadence, render_ahead switched on).
	class CreditLatch
	{
	public:
		static constexpr double kReleaseSeconds = 2.0;
		static constexpr double kCadenceChange = 0.02;   // refreshes per source frame, as the phase reset

		void Reset();
		// A frame's plan was queued: the credit for its lead at this cadence.
		size_t Commit(double lead, double sourcePeriod, double cadenceRatio);
		// r6 fix 4: the frames the delay budget decided (FitDelayBudget's ceil credit).
		size_t CommitFrames(size_t wanted, double cadenceRatio);
		// A frame not queued by the plan: the credit stays until the chain has been
		// broken for kReleaseSeconds.
		size_t Break(double now);
		size_t Frames() const { return frames; }

	private:
		size_t frames = 0;
		double ratio = 0.0;
		double brokenSince = -1.0;
	};

	// The VP-owned chain's depth (bug hunt 05 M6). Low latency, and content without
	// extras (maxExtras 0, e.g. 50/60p on 60 Hz) or a cadence not known yet, keep
	// today's chain: 3 buffers, a frame latency of 2 (owner: low latency keeps today's
	// behaviour). Render-ahead with extras: SwapchainBuffers(ratio) and
	// kQueuedFrameLatency. Before, the chain was made before the first frame set the
	// source rate, so it took 6 buffers and a latency of 3 whatever the content.
	struct ChainDepth
	{
		int buffers = kMinBuffers;
		unsigned latency = 2;
		bool operator==(const ChainDepth& o) const { return buffers == o.buffers && latency == o.latency; }
		bool operator!=(const ChainDepth& o) const { return !(*this == o); }
	};

	inline ChainDepth ChainDepthFor(bool renderAhead, bool lowLatency, double ratio)
	{
		ChainDepth depth;
		if (!renderAhead || lowLatency || MaxExtras(ratio) == 0)
			return depth;
		depth.buffers = SwapchainBuffers(ratio);
		depth.latency = kQueuedFrameLatency;
		return depth;
	}

	// ---------------------------------------------------------------------
	// The frame planner.

	struct FrameInput
	{
		double filmTime = 0.0;        // A's time on the film / capture clock (its callback)
		double sourcePeriod = 0.0;    // P_s
		double displayPeriod = 0.0;   // P_d
		double firstVsync = 0.0;      // the predicted vsync of A's own present
		double latencyFloor = 0.0;    // L: the floor of (first vsync - film time), lead excluded
		double lead = 0.0;            // the planned lead (PlannedLead)
		double strength = 0.0;        // the extras' strength s
		int evenCycle = 0;            // N on an even cadence (extras at k/N), else 0
		int maxExtras = 0;            // the cap (MaxExtras of the ratio)
		int dropExtras = 0;           // extras to drop: lateness + the gate's ladder
		double arrivalJitter = 0.0;   // measured arrival jitter (s, Schedule::NoteArrival): widens the phase tolerance
	};

	struct Slot
	{
		double vsync = 0.0;    // the refresh this slot fills
		double delta = 0.0;    // its phase (0 = A, 1 = B)
		float shift = 0.0f;    // s * delta (or s * k/N): what the warp moves by
		bool render = false;   // an extra is rendered; false = A (or the last extra) holds
		bool dropped = false;  // a render slot the drop (lateness / ladder) turned into a hold
		int interval = 1;      // the extra's SyncInterval (1 + the holds before it)
	};

	struct FramePlan
	{
		bool valid = false;
		int refreshes = 1;            // the refreshes A owns, its own included
		std::vector<Slot> slots;      // A's refreshes after its own
		int nextInterval = 1;         // B's present: 1 + the holds after the last extra
		double nextFirstVsync = 0.0;  // where B lands when it is ready in time
		double phi0 = 0.0;            // A's own refresh's phase
		int rendered = 0;             // extras rendered
		int dropped = 0;              // extras dropped
	};

	// The phase of the refresh at vsync for frame A: (V - film time - L - lead) / P_s.
	inline double Phase(const FrameInput& in, double vsync)
	{
		return (vsync - in.filmTime - in.latencyFloor - in.lead) / in.sourcePeriod;
	}

	// A phase within kPhaseEpsilon of 0 is A's own time (rounding of the restart lead,
	// which is a whole number of refreshes): a hold, not an extra with no shift.
	constexpr double kPhaseEpsilon = 1e-6;

	// The phase boundaries' tolerance, expressed in phase: at least kTolerance
	// refreshes, or the measured arrival jitter when larger, at most
	// kMaxToleranceRefreshes. Arrival jitter moves every phase of a frame by the same
	// small amount; without a tolerance a refresh at phase 1 - jitter stays with A on a
	// whole ratio, so A owns n+1 refreshes and B n-1 (Bug hunt 05 H2: 3:1 / 1:3 splits
	// on 30p at 60 Hz). A refresh within it below 1 belongs to B (B's own picture then
	// shows at most the tolerance early instead of up to a refresh late), and a phase
	// within it of 0 is A's own time (a hold, not an extra with a near-zero shift).
	constexpr double kMaxToleranceRefreshes = 0.45;
	constexpr double kJitterMargin = 1.5;   // over the decaying peak (an anchor at a jitter extreme)
	inline double PhaseTolerance(const FrameInput& in)
	{
		if (!(in.sourcePeriod > 0.0) || !(in.displayPeriod > 0.0))
			return kPhaseEpsilon;
		const double jitterRefreshes = in.arrivalJitter > 0.0 && std::isfinite(in.arrivalJitter) ?
			kJitterMargin * in.arrivalJitter / in.displayPeriod : 0.0;
		const double refreshes = (std::min)(kMaxToleranceRefreshes, (std::max)(kTolerance, jitterRefreshes));
		return (std::max)(kPhaseEpsilon, refreshes * in.displayPeriod / in.sourcePeriod);
	}

	float ShiftFor(const FrameInput& in, double delta);

	// Recomputes the intervals from the render flags.
	void AssignIntervals(FramePlan& plan);
	bool IntervalsFit(const FramePlan& plan);

	// All of A's refreshes and their phases. A owns the refreshes from its own
	// (firstVsync) while their phase is below 1. A refresh with phase <= 0 (A shown
	// before its time: a restart with the lead) holds A; the others render an extra,
	// except the `dropExtras` with the smallest s*delta (owner 2026-10-17: the least
	// visible extra goes first), so long as no present needs an interval above DXGI's.
	FramePlan PlanFrame(const FrameInput& in);

	// ---------------------------------------------------------------------
	// The schedule: where the next present lands. Closed loop with DXGI's frame
	// statistics (a present's real vsync corrects the chain; one later than planned
	// is late), open loop without (the internal panel: the chain alone).

	class Schedule
	{
	public:
		void Reset();

		// L, the constant that fixes which refresh is phase 0 (FrameInput::latencyFloor),
		// for the frame whose own present lands at firstVsync (FirstVsync). Fixed at the
		// anchor: a restart's sample (first vsync - film time, the lead excluded) - and a
		// restart follows every Break, generation change and chain too far ahead or
		// behind. A chained frame keeps it (Bug hunt 05 H1): its sample is >= L by
		// construction (the ownership loop picks the first vsync at phase >= 1), so a
		// floor or percentile over chained samples ratcheted upward on every inexact
		// cadence (23.976 on 60: 12 -> 121 ms in 120 s, more refreshes planned than the
		// display gives). A closed-loop or open-loop correction (Observe / NoteLate)
		// moves the chain and not L: the next frame's phases follow, it owns the
		// refreshes back (FIFO: the intervals' sum is what the display shows), and the
		// chain returns to the anchor's latency, which stays bounded.
		// withoutLead (s): a restart that must add no latency anchors with the lead taken
		// off, so A's own refresh is at phase 0 instead of holding for the lead (a re-anchor
		// after a backlog flush: render-ahead on-screen 2026-10-17). In open loop the lead's
		// holds are real display time, which FIFO back-pressure turns into queued input
		// frames: the flush's re-anchor holding them again overflowed the queue once more,
		// a cascade of flushes and re-anchors.
		double AnchorLatency(bool restart, double firstVsync, double filmTime, double withoutLead = 0.0);
		bool Anchored() const { return anchored; }

		// The anchor's L is too late (render-ahead on-screen 2026-10-17): a chained frame
		// whose own refresh comes more than a source period before the anchor would place
		// it (phi0 below the restart's own -lead/P_s by more than one), for a second of
		// film time without a break. An anchor taken while frames waited in a backlog (the
		// renderer starting: L 1.1-1.5 s on the laptop) otherwise stays for good: every
		// frame then holds the ownership cap (about 8 refreshes at 24/60), output runs at a
		// third of the source rate and the input queue drops two frames in three. A frame
		// the anchor places too early is never corrected by FirstVsync (the chain is ahead,
		// not behind). True: replace the anchor now (the caller restarts on this frame's
		// own vsync, a re-anchor, not late). One short dip (a queue that drained a frame)
		// does not: the frame holds until its time, as designed.
		bool AnchorTooLate(double firstVsync, double filmTime, double lead, double sourcePeriod);
		unsigned long long AnchorsLowered() const { return anchorsLowered; }

		// The arrival jitter the phase tolerance allows for (FrameInput::arrivalJitter),
		// from the film times themselves: the peak of |film - previous film - P_s| (the
		// spread of two arrivals, what an anchored chain sees between its anchor and a
		// later frame), decaying slowly (half-life about 700 frames). A step of half a
		// source period or more is a dropped or repeated frame, not jitter. Kept across
		// breaks (it belongs to the source); Reset clears it.
		double NoteArrival(double filmTime, double sourcePeriod);
		double ArrivalJitter() const { return arrivalJitter; }

		bool Active() const { return active; }
		double NextVsync() const { return nextVsync; }

		// The vsync A's own present (made at `now`) lands on: the chain's next
		// refresh when it is still ahead, else (a restart, or the chain fell behind)
		// the first refresh at or after `earliest`, on the vsync grid when known
		// (gridVsync > 0: any vsync seen on the display). restart reports a new anchor;
		// behind, that the chain was active but its refresh had passed (the frame is
		// late: the next frame drops one extra).
		// maxAhead (s, 0 = no bound): the furthest a present made now can land - the
		// presents the queue holds, the lead and a margin. A chain further ahead than
		// that is not real (a burst of frames planned faster than they were shown, e.g.
		// after a backlog flush; the open loop never sees it): a restart, not late
		// (render-ahead follow-up 2026-10-17).
		double FirstVsync(double earliest, double displayPeriod, double gridVsync, bool& restart, bool& behind,
			double maxAhead = 0.0) const;

		// After A's plan is queued: B's refresh, and A's present ids with the vsync
		// each was planned for (for the lateness check).
		void Commit(double nextFirstVsync, const std::vector<std::pair<uint32_t, double>>& planned);

		void Break() {
			active = false;
			pending.clear();
			reanchorPending = false;
		}

		// DXGI saw present `presentId` on screen at vsync `actual`. A present shown
		// more than half a refresh after its planned vsync is late: the chain moves by
		// the difference, and the next frame drops one extra (design step 4). Returns
		// true when late.
		// The first observation after a new anchor re-anchors only (bug hunt 05 M2): a
		// restart plans A on the first vsync after its Present returned, while its GPU
		// work may still run, so A often lands a refresh or more later. That is where the
		// chain really starts, not lateness: the chain moves, nothing is dropped, and it
		// is not late (the gate does not step down).
		bool Observe(uint32_t presentId, double actual, double displayPeriod);

		// Open loop (no statistics): a present seen late by its QPC return time
		// (OpenLoopDisplayRate::LateRefreshes). As Observe: the chain and the
		// pending plans move by the refreshes, and the next frame drops one extra.
		// The first after a new anchor re-anchors only (as Observe). Returns true when
		// it counts as late (an open-loop drift correction: the gate takes it only when
		// sustained, SustainedLateness).
		bool NoteLate(int refreshes, double displayPeriod);

		// The drops lateness asks of the next frame (consumed).
		int TakeLateDrops();

		size_t Pending() const { return pending.size(); }
		unsigned long long EarlyCorrections() const { return earlyCorrections; }
		unsigned long long Reanchors() const { return reanchors; }
		// The last present matched with its plan: its id and shown - planned (refreshes),
		// and a count that moves on every match (diagnostics).
		uint32_t LastObservedId() const { return lastObservedId; }
		double LastObservedError() const { return lastObservedError; }
		unsigned long long ObservedCount() const { return observedCount; }

	private:
		unsigned long long earlyCorrections = 0;
		unsigned long long reanchors = 0;
		bool reanchorPending = false;
		uint32_t lastObservedId = 0;
		double lastObservedError = 0.0;
		unsigned long long observedCount = 0;
		bool active = false;
		double nextVsync = 0.0;
		int lateDrops = 0;
		bool anchored = false;
		double anchorLatency = 0.0;   // L at the anchor (AnchorLatency)
		static constexpr double kAnchorLateMarginPeriods = 1.0;   // AnchorTooLate: source periods
		static constexpr double kAnchorLateSeconds = 1.0;         // AnchorTooLate: sustained, film time
		double tooLateSince = -1.0;   // film time of the first frame in the current too-late run
		unsigned long long anchorsLowered = 0;
		static constexpr double kJitterDecay = 0.999;
		bool haveLastFilm = false;
		double lastFilm = 0.0;
		double arrivalJitter = 0.0;   // NoteArrival
		std::deque<std::pair<uint32_t, double>> pending;
	};

	// ---------------------------------------------------------------------
	// The gate (dejudder_gate: period | refresh).

	enum class GateMode { Refresh, Period };

	// dejudder_gate auto: period only with render_ahead (the budget assumes the
	// queued extras); refresh restores the rule before render-ahead.
	inline GateMode ResolveGate(const std::string& setting, bool renderAhead)
	{
		if (!renderAhead)
			return GateMode::Refresh;
		return setting == "refresh" ? GateMode::Refresh : GateMode::Period;
	}

	// Today's rule (dejudder_gate refresh): the extras end at the last extra's vblank
	// and only then does B's whole pipeline start, so it must fit in one refresh.
	inline bool RefreshGateHolds(double workMs, double displayPeriod)
	{
		return workMs + 4.0 > 1000.0 * displayPeriod;
	}

	// The p95 of a cost over the last window (5 s), per slot type.
	class CostWindow
	{
	public:
		static constexpr double kWindowSeconds = 5.0;
		static constexpr size_t kCapacity = 2048;
		void Reset();
		void Add(double now, double ms);
		void Trim(double now);
		size_t Count() const { return samples.size(); }
		size_t QuantileEvaluations() const { return quantileEvaluations; }
		double P95() const;

	private:
		std::deque<std::pair<double, double>> samples;
		mutable bool p95Valid = false;
		mutable double p95Cached = 0.0;
		mutable size_t quantileEvaluations = 0;
	};

	// A cost window that holds its last good p95 when it empties (a degraded level
	// renders fewer extras, none at hold), for kHoldSeconds; then the cost is unknown
	// again (0), so the ladder probes up instead of holding for good (bug hunt 05 H3).
	class KnownCost
	{
	public:
		static constexpr double kHoldSeconds = 30.0;

		explicit KnownCost(size_t minSamples = 4) : minSamples(minSamples) {}
		void Reset();
		void Add(double now, double ms) { window.Add(now, ms); }
		// Trims the window; a measured p95 refreshes the held value.
		void Trim(double now);
		bool Measured() const { return window.Count() >= minSamples && minSamples > 0; }
		size_t Count() const { return window.Count(); }
		size_t QuantileEvaluations() const { return window.QuantileEvaluations(); }
		double P95() const { return window.P95(); }
		// The window's p95 when measured, else the held value (0 = unknown).
		double Current() const;
		bool Known() const { return Measured() || knownMs > 0.0; }

	private:
		CostWindow window;
		size_t minSamples;
		double knownMs = 0.0;
		double knownAt = 0.0;
	};

	// The ladder (owner 2026-10-17: precision is never dropped automatically; a 16-bit
	// cache is a profile choice only):
	//   level 0          full
	//   level 1 (L1)     the sigma-delta takes the de-judder's vectors instead of its own
	//                    search (skipped when it already does)
	//   level 1 + d      d extras dropped per frame, the smallest s*delta first
	//   level 1 + max    hold (no extras)
	inline int DropsAt(int level) { return (std::max)(0, level - 1); }
	inline int HoldLevel(int maxExtras) { return 1 + (std::max)(0, maxExtras); }

	// Average extras per source frame with d dropped: a fraction frac(r) of the
	// frames own ceil(r) refreshes, the rest floor(r) (an even cadence: all r).
	inline double ExtrasPerFrame(double ratio, int drops)
	{
		if (!(ratio > 1.0))
			return 0.0;
		const double lo = std::floor(ratio + kTolerance);
		double frac = ratio - lo;
		if (frac < kTolerance) frac = 0.0;
		const double extrasLo = (std::max)(0.0, lo - 1.0 - drops);
		const double extrasHi = (std::max)(0.0, lo - drops);
		return frac * extrasHi + (1.0 - frac) * extrasLo;
	}

	inline int MaxExtrasPerFrame(double ratio, int drops)
	{
		return (std::max)(0, MaxExtras(ratio) - drops);
	}

	struct GateCosts
	{
		double newFrameMs = 0.0;       // N: a new frame's whole render (p95)
		double extraMs = 0.0;          // X: one extra (p95), as it runs now
		double extraCheaperMs = 0.0;   // X at L1 (the de-judder's vectors), 0 = not known
		double estimateMs = 0.0;       // E: the estimate ahead (p95)
		// S1 amendment (TD design (b)6): GPU work a look-ahead user runs in the spare slot, per
		// source frame (ms; 0 = none). ADDITIVE in the average check only: it never shares a
		// present's refresh, so the single-frame check does not see it.
		double spareSlotMs = 0.0;
	};

	// X per vector mode (bug hunt 05 M7): the extras timed with the sigma-delta's own
	// search (ownMs) and with the de-judder's vectors (externalMs), each priced at the
	// levels that run it. Before, one window held whatever ran: at L1 it held the
	// cheaper extras, so level 0 was priced cheap (the ladder climbed to full, went
	// over budget, dropped back - every ~12 s), and L1's price subtracted the saving a
	// second time. When only one mode is measured the other is estimated from the
	// sigma-delta's own/external time (saving = own - external, never negative).
	// Returns extraMs (level 0) and extraCheaperMs (L1 and below; 0 = no L1).
	GateCosts ExtraCosts(double ownMs, double externalMs, double savingMs, bool l1Available);

	struct GateInput
	{
		double sourcePeriod = 0.0;   // P_s (s)
		double displayPeriod = 0.0;  // P_d (s)
		double utilisation = 0.85;   // u (render_ahead_utilisation)
		double marginMs = 1.0;
		int queueDepth = static_cast<int>(kQueuedFrameLatency);   // Q: presents in flight
		bool l1Available = false;    // the sigma-delta searches itself (dither_vectors own)
		GateCosts costs;
	};

	// The GPU work of one source frame at a level (ms, average over the cadence).
	double FrameCostMs(const GateInput& in, int level);

	// Both checks of the design: the average, sum(N + E + extras * X) + margin <=
	// u * P_s; and the single frame, N + X * n <= (n + Q - 1) * P_d.
	bool Fits(const GateInput& in, int level, double utilisation);

	struct GateChange
	{
		bool changed = false;
		int from = 0;
		int to = 0;
		const char* why = "";
	};

	class Gate
	{
	public:
		static constexpr double kDownSeconds = 2.0;      // over budget this long: one step down
		static constexpr double kUpSeconds = 5.0;        // under u - 0.10 this long: one step up
		static constexpr double kUpAfterDownSeconds = 10.0;
		static constexpr double kUpMargin = 0.10;

		void Reset();
		int Level() const { return level; }

		// The next level down (more degraded) / up, skipping L1 when it changes nothing.
		static int Down(int level, bool l1Available, int maxExtras);
		static int Up(int level, bool l1Available);

		// One step at a time: down after kDownSeconds over budget, or at once on a
		// late frame; up after kUpSeconds with the level above under u - 0.10, and no
		// sooner than kUpAfterDownSeconds after the last step down.
		GateChange Update(double now, const GateInput& in, bool lateFrame);

		// AG-code / GEM-182 (IC-2 R7, OD 11-21 Q11): sync level from the ONE OverloadArbiter without running a second budget timer.
		GateChange SyncFromArbiter(int targetLevel, int maxExtras, const char* why);

	private:
		int level = 0;
		double overSince = -1.0;
		double underSince = -1.0;
		double lastDown = -1e9;
	};

	// Lateness that moves the ladder only when sustained (bug hunt 05 M5): an open-loop
	// drift correction (a present seen late by its QPC return, Schedule::NoteLate)
	// moves the chain and drops an extra, but on its own it is the plan's display rate
	// drifting from the display, not the GPU falling behind. kCount corrections within
	// kWindowSeconds are lateness for the gate.
	class SustainedLateness
	{
	public:
		static constexpr size_t kCount = 2;
		static constexpr double kWindowSeconds = 2.0;

		void Reset() { times.clear(); }
		// A correction at `now`; true when it makes kCount within the window (the gate
		// steps down, and the count starts again).
		bool Note(double now);

	private:
		std::deque<double> times;
	};

	// What the gate's measurements belong to (bug hunt 05 H3): a new queue generation,
	// a new cadence (refreshes per source frame) or render_ahead switched on starts the
	// gate, its cost windows and the queue credit again. Changed reports a new epoch
	// (the first call too). The temporal-detail key (mode and look-ahead depth, TdEpochState)
	// is a further epoch input: a change of it starts the gate again (owner decision OUTPUT 22).
	enum class TdEpochMode : uint8_t { Off = 0, Shadow = 1, On = 2 };

	struct TdEpochState
	{
		TdEpochMode mode = TdEpochMode::Off;
		int aheadFrames = 0;

		// Off is 0 whatever the depth, so TD off leaves the epoch as it was.
		uint32_t Key() const
		{
			if (mode == TdEpochMode::Off)
				return 0;
			const int depth = (std::max)(0, (std::min)(aheadFrames, 255));
			return static_cast<uint32_t>(mode) | (static_cast<uint32_t>(depth) << 8);
		}
	};

	// The temporal_detail setting (off | shadow | on) and look-ahead depth as an epoch state;
	// anything other than "shadow" or "on" is off (aheadFrames = 0, Key() = 0 regardless of requested depth).
	// Active modes snap aheadFrames to the discrete supported depths {DelayBudget::kDesignDepth, VpSkeleton::kAheadCeiling}
	// (matching TdV2::ClampLookaheadFrames so RenderAheadPolicy and TdV2Settings never diverge on intermediate values).
	inline TdEpochState TdEpochStateFor(const std::string& temporalDetail, int aheadFrames = DelayBudget::kDesignDepth)
	{
		constexpr int kExtendedAhead = static_cast<int>(VpSkeleton::kAheadCeiling);
		const int clampedAhead = aheadFrames >= kExtendedAhead ? kExtendedAhead : DelayBudget::kDesignDepth;
		if (temporalDetail == "shadow")
			return { TdEpochMode::Shadow, clampedAhead };
		if (temporalDetail == "on")
			return { TdEpochMode::On, clampedAhead };
		return {};
	}

	// Plain-English decision text recorded when the TD epoch key changes (mode or look-ahead depth).
	inline std::string TdEpochDecisionText(const TdEpochState& td)
	{
		const char* const mode = td.mode == TdEpochMode::On ? "on" :
			td.mode == TdEpochMode::Shadow ? "shadow" : "off";
		return "temporal detail " + std::string(mode) + ", " + std::to_string(td.aheadFrames) +
			" ahead: the render-ahead gate starts again";
	}

	class GateEpoch
	{
	public:
		static constexpr double kCadenceChange = 0.02;   // as the de-judder's phase reset

		void Invalidate() { valid = false; }
		bool Changed(uint64_t generation, double cadenceRatio);

		// A new temporal-detail key starts a new epoch; the same key changes nothing.
		bool SetTdKey(uint32_t key)
		{
			if (key == tdKey)
				return false;
			tdKey = key;
			valid = false;
			return true;
		}

	private:
		bool valid = false;
		uint32_t tdKey = 0;
		uint64_t currentGeneration = 0;
		double currentRatio = 0.0;
	};

	std::string LevelName(int level, int maxExtras);

	// ---------------------------------------------------------------------
	// The Presenter API (M2 P6-4, doc 77 decision 4: interface first).
	//
	// The render-ahead presentation state - the present chain, the gate and its cost
	// windows, the epoch, the drift lateness, the queue credit and the chain depth -
	// and the decisions made on it each frame, in one object the renderer owns
	// (render-loop thread, except the two atomics). Pure: no GPU, no logging; the
	// methods take `now` from the caller (Now() is the steady clock the renderer
	// passes, P6 rest), and the caller logs from the results, so its log lines and
	// diagnostics stay where they were. The GPU timers stay renderer objects passed in
	// (ResolveTimers). P6 rest (doc 93 WAVE 3) adds the delay-budget activation, the
	// commit, the named chain restart and the present bookkeeping the de-judder
	// extension reads (P5c), so the extras read one object; the renderer keeps one
	// alias per moved member. Behaviour is the renderer's before P6-4, line for line.

	// What the gate needs from the renderer for one source period.
	struct PresenterGateFrame
	{
		double sourcePeriod = 0.0;       // P_s (s)
		double displayPeriod = 0.0;      // P_d (s)
		double utilisation = 0.85;       // render_ahead_utilisation
		bool vpOwnedChain = false;       // the VP-owned chain exists: its latency is Q, else 2
		bool l1Available = false;        // dither_vectors own and the sigma-delta supports vectors
		double ditherMsOwn = 0.0;        // the sigma-delta's measured ms with its own search
		double ditherMsExternal = 0.0;   // ... and with the de-judder's vectors
		bool late = false;               // a late frame (steps the ladder down at once)
		int maxExtras = 0;               // the most extras a source frame owns at this cadence
	};

	// The gate's answer, with what the caller logs.
	struct PresenterGateResult
	{
		int level = 0;                   // the ladder's level after the update
		bool evaluated = false;          // Gate::Update ran (measured, or a late frame)
		bool probing = false;            // degraded with no extra cost known (one step up probes)
		GateChange change;               // valid when evaluated
		GateInput input;                 // the costs and budget the gate saw
	};

	// One queued plan, as the renderer commits it (Presenter::Commit).
	struct PresenterCommit
	{
		double nextFirstVsync = 0.0;     // FramePlan::nextFirstVsync: where B lands
		int nextInterval = 1;            // FramePlan::nextInterval: B's SyncInterval
		uint32_t expectedPresent = 0;    // the present id B should get (last + 1; 0 = not known)
		int lateRefreshes = 0;           // open loop: the most an extra was late by its QPC return (0: none)
		double displayPeriod = 0.0;      // P_d (s), for the open-loop lateness
		bool storeCredit = false;        // an extras frame: the queue credit is (re)stored
		bool queueCredit = false;        // render_ahead_queue_credit
		double cadenceRatio = 0.0;       // refreshes per source frame (the credit latch)
	};

	// UpdateBudget's answer: whether the veto changes (the caller logs, then
	// ApplyBudgetVeto) and the new veto.
	struct PresenterBudgetChange
	{
		bool changed = false;
		bool veto = false;
	};

	class Presenter
	{
	public:
		// The steady clock in seconds (the renderer's RenderAheadNow).
		static double Now()
		{
			return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		Schedule schedule;
		Gate gate;
		CostWindow newFrameCost;
		// X per vector mode (bug hunt 05 M7): the sigma-delta's own search / the de-judder's
		// vectors; E, the estimate ahead. Each holds its last p95 for a while when it empties.
		KnownCost extraCostOwn{ 4 }, extraCostExternal{ 4 }, estimateCost{ 1 };
		double latchedOwnSavingMs = 0.0;         // latched L0 - L1 extra cost saving across KnownCost expiry
		double latchedOwnSavingBaselineNewFrameMs = 0.0;   // newFrameCost P95 when latchedOwnSavingMs was measured
		double failedProbeExtraMs = 0.0;         // extra cost latched on overload step-down into Hold
		double failedProbeExtraCheaperMs = 0.0;  // cheaper L1 extra cost latched on overload step-down into Hold
		double failedProbeEstimateMs = 0.0;      // estimate cost latched on overload step-down into Hold
		double holdBaselineNewFrameMs = 0.0;     // newFrameCost P95 when Hold was entered
		GateEpoch epoch;                 // generation / cadence / render_ahead on (H3) / TD key
		SustainedLateness driftLateness; // open-loop drift corrections (M5)
		CreditLatch credit;              // render_ahead_queue_credit, latched (M4)
		ChainDepth chainDepth;           // the VP-owned chain as created (M6)
		unsigned long long gateResets = 0;
		bool committed = false;          // this frame's plan was queued
		bool l1 = false;                 // the ladder's L1: the de-judder's vectors for the sigma-delta
		int mainInterval = 1;            // SyncInterval of the next main present (holds after the last extra)
		double targetLeadMs = 0.0;       // A's planned refresh after its Present returned (ms)
		std::atomic<double> estimatedLeadMs{ 0.0 };   // open loop: the planned lead, an estimate (L3); 0 = none (any thread)
		std::atomic<size_t> creditFrames{ 0 };        // render_ahead_queue_credit: frames the queue target gives back (any thread)
		int lastMainInterval = 1;        // the last main present's SyncInterval (diagnostics)
		unsigned long long intervalPresents = 0;   // main presents made after holds

		// PHASE 1 of the host seams plan (refs/107 s2.4 item 1; owner E3 2026-11-11): Bill's present path has no
		// render-ahead, so in the Original pathway every report below returns at once (`// VPV-GATED`, verified by
		// tools/check_hook_gating.py). The fact comes from the host's settings seam (CoreSegments.inl
		// UpdatePipelineSlots); ENTERING Original breaks the chain and resets the gate once, ungated, so no plan,
		// credit or ladder level outlives the switch. Render thread, as the reports. Returns true when entered.
		bool originalPathway = false;
		bool SetOriginalPathway(bool on, double now);
		// r6 fix 4 (P6 rest S1): render-ahead only inside the fixed delay budget
		// (FitDelayBudget); vetoed, the plain per-refresh path runs as with render_ahead off.
		bool budgetVeto = false;
		size_t budgetCredit = 0;         // the frames the budget lets the queue give back
		// The analysis floor's inputs (S1, TD-readiness 93 (a)2): the frames the queue keeps for
		// its look-ahead users (any thread; 0 = none) and who gives way when it competes with
		// the credit (the owner's policy; CreditWins = today).
		std::atomic<size_t> analysisFloor{ 0 };
		FloorPolicy floorPolicy = FloorPolicy::CreditWins;
		// The queue's capacity for RaiseQueue's cap (audit S1; any thread; 0 = not known: no cap). RaiseQueue here must be
		// set together with VpFixedBudgetPolicy::SetRaiseQueueForAnalysis (the queue target); the coupling test
		// TheTwoRaiseQueueSwitchesAgreeOnTheRaisedQueue pins that both give the same raised queue.
		std::atomic<size_t> queueCapacity{ 0 };
		std::atomic<size_t> activeQueueTarget{ 0 };      // W23-C2-S4-H2: active queue target (may include credit)
		std::atomic<size_t> preCreditQueueTarget{ 0 };   // F179: target with renderAheadCreditFrames = 0 for StepDelayBudget
		// The spare-slot GPU ms per source frame a look-ahead user declares (S1 amendment; any
		// thread; 0 = none): GateCosts::spareSlotMs, added to the gate's average check.
		std::atomic<double> spareSlotMs{ 0.0 };
		// AG-code / GEM-182: when SkeletonModule owns the ONE OverloadArbiter, it is the sole overload controller.
		// Render thread only (same contract as UpdateGate / gate / originalPathway).
		bool overloadArbiterConnected = false;
		bool overloadExtrasAllowed = true;          // VpSkeleton::ExtrasAllowed(arbiter.State())
		bool extrasConfiguredForArbiter = false;    // source cadence wants extras (frame.maxExtras > 0); prevents ExtrasStepDown oscillation
		bool spareBacklogDrain = false;             // R8: render thread queue > target; withhold PostPresentSpare until backlog drains
		void SyncOverloadState(bool connected, bool extrasAllowed);
		// The vector mode each extra's GPU timer ran with (timer serial -> de-judder vectors).
		std::deque<std::pair<unsigned long long, bool>> extraTimerModes;

		// Present bookkeeping (P6 rest S3), read by the de-judder extension (P5c).
		// Present ids of recent extras and the refresh each main present (A) showed on, so
		// presentation telemetry sees what it would without extras; ids belong to one
		// swapchain (identity only, not owned).
		std::deque<uint32_t> extraIds;
		std::deque<std::pair<uint32_t, uint32_t>> mainRefresh;
		const void* idsSwapchain = nullptr;
		// The display rate the extras plan with (OpenLoopDisplayRate::Choice; DisplayRateSource, doc 46).
		OpenLoopDisplayRate::Choice displayRate;
		uint32_t expectedPresent = 0;    // the present id the next main present should get (chain continuity)
		double lead = 0.0;               // the planned lead (s)
		unsigned long long frames = 0, restarts = 0, late = 0, dropped = 0, held = 0;
		// Diagnostics (render-ahead follow-up 2026-10-17): each planned present's SyncInterval
		// and, from the statistics, shown - planned in refreshes per kind (interval 1 or a
		// present after holds).
		std::deque<std::pair<uint32_t, int>> presentIntervals;
		unsigned long long observedSeen = 0;
		double shownError[2] = { 0.0, 0.0 };
		unsigned long long shownCount[2] = { 0, 0 }, shownOnTime[2] = { 0, 0 };
		// Open loop (no statistics).
		unsigned long long openLoopFrames = 0, lateByPresent = 0;
		unsigned long long flushReanchors = 0;   // new anchors after a backlog flush
		bool openLoopLate = false;       // seen on the last frame's extras: the gate's lateness for this one
		// P6-S4-MATCHED: host-supplied matched-rate (maxExtras == 0) context + latest committed B3-Z slot.
		struct MatchedRateState { bool enabled = false, active = false; double sourceHz = 0.0, displayHz = 0.0, releaseAt = 0.0, postPresentSlotSeconds = 0.0; } matchedRate;

		// The chain ends (a frame not queued by the plan): the next present is not
		// predicted. The queue credit is latched (bug hunt 05 M4): a single break keeps
		// it; it is returned once the chain has stayed broken for CreditLatch::kReleaseSeconds.
		void Break(double now)   // VPV-GATED
		{
			if (originalPathway) return;
			schedule.Break();
			mainInterval = 1;
			targetLeadMs = 0.0;
			matchedRate.active = false;
			matchedRate.releaseAt = 0.0;
			matchedRate.postPresentSlotSeconds = 0.0;
			creditFrames.store(credit.Break(now), std::memory_order_release);
			estimatedLeadMs.store(0.0, std::memory_order_relaxed);
		}

		// A new epoch for the gate (bug hunt 05 H3): the ladder, its cost windows, the
		// held costs, the drift-lateness count and the queue credit start again.
		// Returns the level before the reset (0 in the Original pathway: nothing to reset).
		int ResetGate()   // VPV-GATED
		{
			if (originalPathway) return 0;
			const int level = gate.Level();
			gate.Reset();
			newFrameCost.Reset();
			extraCostOwn.Reset();
			extraCostExternal.Reset();
			estimateCost.Reset();
			latchedOwnSavingMs = 0.0;
			latchedOwnSavingBaselineNewFrameMs = 0.0;
			failedProbeExtraMs = 0.0;
			failedProbeExtraCheaperMs = 0.0;
			failedProbeEstimateMs = 0.0;
			holdBaselineNewFrameMs = 0.0;
			driftLateness.Reset();
			credit.Reset();
			creditFrames.store(0, std::memory_order_release);
			l1 = false;
			extrasConfiguredForArbiter = false;
			++gateResets;
			return level;
		}

		// The gate per source period (dejudder_gate period): p95 costs over 5 s, the
		// average and single-frame budgets, the ladder one step at a time.
		PresenterGateResult UpdateGateActive(double now, const PresenterGateFrame& frame);
		PresenterGateResult UpdateGate(double now, const PresenterGateFrame& frame)   // VPV-GATED
		{
			if (originalPathway) return PresenterGateResult();   // not evaluated, level 0
			return UpdateGateActive(now, frame);
		}

		// The SyncInterval for the main present now being made: the holds the last plan
		// left after its last extra (taken at the main present's entry, so every exit
		// consumes it, bug hunt 05 L2), 1 otherwise; at most kMaxSyncInterval.
		int TakeMainInterval(int pending)   // VPV-GATED
		{
			if (originalPathway) return 1;   // Bill presents every main frame at SyncInterval 1
			const int interval = (std::max)(1, (std::min)(pending, kMaxSyncInterval));
			lastMainInterval = interval;
			if (interval > 1)
				++intervalPresents;
			return interval;
		}

		// ---- P6 rest S1: the delay budget and the activation ----

		// Retro gate F2 (conflict 14): the Presenter runs when render_ahead OR temporal detail
		// is on. tdOn has no settings key; default off; set by the TD wiring through
		// SetTemporalDetailOn. With it off every answer below is today's render_ahead rule.
		bool tdOn = false;
		bool On(bool renderAheadOn) const { return renderAheadOn || tdOn; }

		// The Presenter on and inside the delay budget.
		bool Active(bool renderAheadOn) const { return On(renderAheadOn) && !budgetVeto; }

		// A settings apply from renderAheadBefore to renderAheadNow: true when the Presenter
		// switches on (the gate's epoch is invalidated, bug hunt 05 H3). TD on already: no change.
		bool ActivatesOn(bool renderAheadBefore, bool renderAheadNow)
		{
			const bool on = !On(renderAheadBefore) && On(renderAheadNow);
			if (on)
				epoch.Invalidate();
			return on;
		}

		// The temporal_detail setting's epoch key (mode and look-ahead depth): any change starts
		// the gate again; true when it did. Activation (tdOn) is not touched here.
		TdEpochState temporalDetail;
		bool SetTemporalDetail(const TdEpochState& s)
		{
			temporalDetail = s;
			return epoch.SetTdKey(s.Key());
		}

		// The TD wiring's switch: on while the Presenter was off starts the gate again.
		void SetTemporalDetailOn(bool on, bool renderAheadOn)
		{
			if (on && !On(renderAheadOn))
				epoch.Invalidate();
			tdOn = on;
		}

		// render_ahead off: no veto, no credit (the caller releases its fallback).
		void ClearBudget()
		{
			budgetVeto = false;
			budgetCredit = 0;
		}

		// The budget's decision for this source: the credit is stored; the veto is only
		// reported (the caller logs a change, then calls ApplyBudgetVeto).
		PresenterBudgetChange UpdateBudget(const BudgetDecision& d)
		{
			budgetCredit = d.fits ? d.creditFrames : 0;
			PresenterBudgetChange change;
			change.veto = !d.fits;
			change.changed = change.veto != budgetVeto;
			return change;
		}

		// The budget for this source with the Presenter's floor inputs.
		BudgetDecision FitBudget(double sourcePeriod, double displayPeriod, size_t queueFrames, bool creditOn) const
		{
			return FitDelayBudget(sourcePeriod, displayPeriod, queueFrames, creditOn,
				analysisFloor.load(std::memory_order_acquire), floorPolicy, queueCapacity.load(std::memory_order_acquire));
		}

		// The visible line when the floor and the credit compete (both policies; empty when
		// they do not): what was vetoed or kept and why.
		static std::string FloorReport(const BudgetDecision& d, FloorPolicy policy);

		// A changed veto: off breaks the chain and returns the credit at once; on starts
		// the gate again (as render_ahead switched on).
		void ApplyBudgetVeto(bool veto, double now);

		// The vector mode an extra's GPU timer ran with (true: the de-judder's vectors), by
		// its submission serial; older entries are dropped. Unknown: `lastExternal` (the
		// last extra's).
		bool TakeExtraTimerMode(unsigned long long serial, bool lastExternal);

		// A timed extra: its serial's vector mode (the 64 newest kept).
		void NoteExtraTimerMode(unsigned long long serial, bool external);

		// The extras' (X) and the estimate ahead's (E) GPU times, resolved late, never
		// flushing: up to 8 per timer into the cost windows. The timers and their context
		// stay the renderer's (AlphaD3D11FrameGpuTimer); the caller checks they exist.
		template <class Timer, class Context>
		void ResolveTimers(Timer& extraTimer, Timer& estimateTimer, Context* context, double now, bool lastExternal)
		{
			for (int timer = 0; timer < 2; ++timer)
			{
				Timer& source = timer == 0 ? extraTimer : estimateTimer;
				for (int resolved = 0; resolved < 8; ++resolved)
				{
					typename Timer::Sample sample;
					const typename Timer::ResolveResult result = source.TryResolveOldest(context, sample);
					if (result == Timer::ResolveResult::Resolved)
					{
						if (timer == 1)
							estimateCost.Add(now, sample.milliseconds);
						else
							(TakeExtraTimerMode(sample.submissionSerial, lastExternal) ? extraCostExternal :
								extraCostOwn).Add(now, sample.milliseconds);
					}
					else if (result != Timer::ResolveResult::Discarded)
						break;
				}
			}
		}

		// ---- P6 rest S2: the commit ----

		// A frame starts: its plan is not queued yet.
		void BeginFrame() { committed = false; }

		// The plan is queued: B lands at the refresh after A's last one, with the holds
		// after the last extra as its interval. Open-loop lateness moves the chain as a
		// statistics-observed late present would (the first after a new anchor re-anchors
		// only, bug hunt 05 M2). An extras frame stores the queue credit, latched while the
		// cadence holds (M4); a hold-only frame leaves it as it is.
		void Commit(const PresenterCommit& c, const std::vector<std::pair<uint32_t, double>>& plannedIds);

		// Open loop (hunt 2 05-renderahead L3): the target is not measured, so a queued
		// frame's planned lead is published as an estimate; 0 otherwise.
		void PublishEstimatedLead(bool targetTimingKnown);

		// ---- P6 rest S4: the named chain restart ----

		// A new anchor only: the schedule's pending presents no longer apply. NOT Break(now):
		// the main interval, the target lead, the latched credit and the estimate stay (the
		// renderer's six direct schedule breaks - a new generation or cadence, a resync, a
		// present outside the plan, a backlog flush, a restart, a re-anchor - as before P6).
		void RestartChain() { schedule.Break(); }

		// ---- P6 rest S3: the present bookkeeping ----

		// Present ids belong to one swapchain: another one starts them again.
		void NoteIdsSwapchain(const void* swapchain);

		// Teardown: no ids, no swapchain.
		void ClearPresentIds();

		// An extra was presented with this id (the 256 newest kept).
		void NoteExtraPresent(uint32_t presentId);

		// The main present `presentId` showed on refresh `refresh` (the 64 newest kept).
		void NoteMainRefresh(uint32_t presentId, uint32_t refresh);

		// The statistics' latest present: kept as a main present's refresh unless it is
		// an extra or already the newest kept.
		void NoteStatisticsPresent(uint32_t presentId, uint32_t refresh);

		// A planned present's SyncInterval (diagnostics); `keep` > 0 keeps that many newest.
		void NotePresentInterval(uint32_t presentId, int interval, size_t keep);

		// A new observation by the schedule: its shown - planned error counted per kind
		// (interval 1, or a present after holds) when its interval is known.
		void NoteObservation();
	};
}

// CC series C: the render-ahead steps the renderer host calls (free functions, VP-V compiled code in RenderAheadHostSteps.cpp)
// come with the policy, so the host needs no include line of its own.
#include "RenderAheadHostSteps.h"
