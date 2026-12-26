#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <vprenderer/AlphaQueuePolicy.h>
#include <VP-V/modules/input/queue_timing/VpQueueRules.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <VP-V/modules/motion/consumers/InterpolationTimeline.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>
#include <VP-V/modules/output/presentation/PresenterAfterPresent.h>
#include <VP-V/modules/output/presentation/OpenLoopDisplayRate.h>
#include <DisplayRefreshRatePolicy.h>
#include <VP-V/core/RateBounds.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/core/DelayBudget.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// docs/VP-render-ahead-design.md "Tests / CPU": the render-ahead planner (refresh
// counts and phases), lateness, open-loop operation, the gate's budgets, ladder and
// hysteresis, a FIFO scheduler simulation with jitter, and the helpers that came with
// it (the LED look-ahead walk, the standalone gap fill, the LED's display time).
// Rates are swept, never fixed in the code under test (owner [[vp-general-not-fixed]]).
namespace RenderAheadPolicyTest
{
	using namespace RenderAhead;

	namespace
	{
		std::wstring Name(double sourceHz, double displayHz)
		{
			return std::to_wstring(sourceHz) + L" on " + std::to_wstring(displayHz);
		}

		const double kSources[] = { 24.0, 25.0, 30.0, 48.0, 50.0, 60.0,
			24000.0 / 1001.0, 30000.0 / 1001.0, 48000.0 / 1001.0, 60000.0 / 1001.0 };
		const double kDisplays[] = { 30.0, 50.0, 60.0, 120.0, 144.0, 60000.0 / 1001.0, 120000.0 / 1001.0 };

		// N of an even cadence (a whole number of refreshes per source frame, two or
		// more: the extras sit at k/N), else 0.
		int EvenCycle(double ratio)
		{
			const double n = std::round(ratio);
			return n >= 2.0 && std::abs(ratio - n) < 1e-9 ? static_cast<int>(n) : 0;
		}

		FrameInput Input(double sourceHz, double displayHz, double filmTime, double firstVsync, double floor)
		{
			FrameInput in;
			in.sourcePeriod = 1.0 / sourceHz;
			in.displayPeriod = 1.0 / displayHz;
			const double ratio = in.sourcePeriod / in.displayPeriod;
			in.filmTime = filmTime;
			in.firstVsync = firstVsync;
			in.latencyFloor = floor;
			in.lead = PlannedLead(in.sourcePeriod, in.displayPeriod);
			in.strength = 1.0;
			in.evenCycle = EvenCycle(ratio);
			in.maxExtras = MaxExtras(ratio);
			return in;
		}

		void CheckIntervals(const FramePlan& plan, const std::wstring& what)
		{
			Assert::IsTrue(plan.nextInterval >= 1 && plan.nextInterval <= kMaxSyncInterval, (what + L": next interval").c_str());
			for (const Slot& slot : plan.slots)
				if (slot.render)
					Assert::IsTrue(slot.interval >= 1 && slot.interval <= kMaxSyncInterval, (what + L": extra interval").c_str());
		}

		// --- The FIFO scheduler simulation -----------------------------------

		struct SimConfig
		{
			double sourceHz = 24.0;
			double displayHz = 60.0;
			double newFrameMs = 0.0;   // N (mean)
			double extraMs = 0.0;      // X (mean)
			double estimateMs = 0.0;   // E (mean), after the first extra
			double jitter = 0.30;      // uniform +-
			double seconds = 600.0;
			unsigned seed = 1;
			int queueDepth = static_cast<int>(kQueuedFrameLatency);   // Q
			bool openLoop = false;     // no DXGI statistics (internal panel)
		};

		struct SimResult
		{
			int frames = 0;
			int presents = 0;
			int late = 0;              // presents shown later than planned (ground truth)
			int lateObserved = 0;      // Schedule::Observe / behind reported late
			int restarts = 0;
			int dropped = 0;
			int extras = 0;
			double minError = 1e9;     // shown - planned over A's own presents
			double maxError = -1e9;
		};

		// The GPU executes N, then each extra X serially (E after the first extra),
		// each +-jitter uniform (seeded). A present's work starts only when the GPU is
		// free, its source frame has arrived, and the present Q before it has been
		// shown (SetMaximumFrameLatency). The display shows one present per vsync,
		// FIFO, no sooner than SyncInterval refreshes after the previous one. The
		// renderer plans each frame after its own present, as LibplaceboVideoRenderer
		// does: the latest present on screen (closed loop) or nothing (open loop),
		// FirstVsync, L at the anchor (AnchorLatency), TakeLateDrops, PlanFrame, Commit.
		SimResult Simulate(const SimConfig& c)
		{
			SimResult r;
			const double Ps = 1.0 / c.sourceHz, Pd = 1.0 / c.displayHz;
			const double ratio = Ps / Pd;
			const double v0 = 0.0013;   // the display's vsync grid
			std::mt19937 rng(c.seed);
			std::uniform_real_distribution<double> jitter(1.0 - c.jitter, 1.0 + c.jitter);
			auto cost = [&](double ms) { return ms * jitter(rng) / 1000.0; };
			auto vsyncAtOrAfter = [&](double t) { return v0 + std::ceil((t - v0) / Pd - 1e-9) * Pd; };

			std::vector<double> shown, planned;
			auto present = [&](double ready, int interval, double plannedVsync)
			{
				double earliest = ready;
				if (!shown.empty())
					earliest = std::max(earliest, shown.back() + std::max(1, interval) * Pd - 1e-9);
				shown.push_back(vsyncAtOrAfter(earliest));
				planned.push_back(plannedVsync);
			};
			auto startAt = [&](double gpuFree)
			{
				const size_t k = shown.size();
				double start = gpuFree;
				if (k >= static_cast<size_t>(c.queueDepth))
					start = std::max(start, shown[k - static_cast<size_t>(c.queueDepth)]);
				return start;
			};

			Schedule schedule;
			double gpuFree = 2.0 * Ps;   // the queue: the first frame starts two source periods in
			int mainInterval = 1;
			const int frames = static_cast<int>(c.seconds / Ps);
			for (int i = 0; i < frames; ++i)
			{
				const double film = i * Ps;
				// A: its whole render, then its present (the interval the last plan set).
				double start = std::max(startAt(gpuFree), film);
				const double done = start + cost(c.newFrameMs);
				gpuFree = done;
				const size_t idA = shown.size();
				const double now = done;
				// The plan (after A's present call, as the renderer).
				double grid = 0.0;
				bool late = false;
				if (!c.openLoop)
				{
					grid = v0;   // a vsync seen on the display before any of ours
					// The latest present shown by now (DXGI reports the latest only).
					size_t latest = idA;
					for (size_t j = idA; j-- > 0;)
						if (shown[j] <= now) { latest = j; break; }
					if (latest < idA)
					{
						grid = shown[latest];
						late = schedule.Observe(static_cast<uint32_t>(latest + 1), shown[latest], Pd);
					}
				}
				bool restart = false, behind = false;
				const double firstVsync = schedule.FirstVsync(now, Pd, grid, restart, behind);
				present(done, mainInterval, firstVsync);
				const double lead = PlannedLead(Ps, Pd);
				// As the renderer: an anchor too late for a second is replaced (a healthy
				// chain never asks; counted as a restart so the assertions see it).
				if (!restart && schedule.AnchorTooLate(firstVsync, film, lead, Ps))
				{
					schedule.Break();
					restart = true;
				}
				const double floor = schedule.AnchorLatency(restart, firstVsync, film);
				if (late || behind) ++r.lateObserved;
				if (restart) ++r.restarts;
				FrameInput in;
				in.filmTime = film;
				in.sourcePeriod = Ps;
				in.displayPeriod = Pd;
				in.firstVsync = firstVsync;
				in.latencyFloor = floor;
				in.lead = lead;
				in.strength = 1.0;
				in.evenCycle = EvenCycle(ratio);
				in.maxExtras = MaxExtras(ratio);
				in.dropExtras = schedule.TakeLateDrops() + (behind ? 1 : 0);
				const FramePlan plan = PlanFrame(in);
				Assert::IsTrue(plan.valid);
				r.dropped += plan.dropped;
				std::vector<std::pair<uint32_t, double>> ids;
				ids.emplace_back(static_cast<uint32_t>(idA + 1), firstVsync);
				bool first = true;
				for (const Slot& slot : plan.slots)
				{
					if (!slot.render)
						continue;
					const double s = startAt(gpuFree);
					const double ready = s + cost(c.extraMs);
					gpuFree = ready;
					ids.emplace_back(static_cast<uint32_t>(shown.size() + 1), slot.vsync);
					present(ready, slot.interval, slot.vsync);
					++r.extras;
					if (first)
					{
						gpuFree += cost(c.estimateMs);
						first = false;
					}
				}
				schedule.Commit(plan.nextFirstVsync, ids);
				mainInterval = plan.nextInterval;
				if (i > 0)
				{
					const double error = shown[idA] - planned[idA];
					r.minError = std::min(r.minError, error);
					r.maxError = std::max(r.maxError, error);
				}
			}
			for (size_t k = 0; k < shown.size(); ++k)
				if (shown[k] > planned[k] + 0.5 * Pd)
					++r.late;
			r.frames = frames;
			r.presents = static_cast<int>(shown.size());
			return r;
		}

		// N for an average of `load` of P_s at the full level (FrameCostMs).
		SimConfig AtLoad(double sourceHz, double displayHz, double load, double extraMs, double estimateMs)
		{
			SimConfig c;
			c.sourceHz = sourceHz;
			c.displayHz = displayHz;
			c.extraMs = extraMs;
			c.estimateMs = estimateMs;
			const double ratio = displayHz / sourceHz;
			const double extras = ExtrasPerFrame(ratio, 0);
			c.newFrameMs = load * 1000.0 / sourceHz - (extras > 0.0 ? estimateMs : 0.0) - extras * extraMs;
			GateInput g;
			g.sourcePeriod = 1.0 / sourceHz;
			g.displayPeriod = 1.0 / displayHz;
			g.costs.newFrameMs = c.newFrameMs;
			g.costs.extraMs = extraMs;
			g.costs.estimateMs = estimateMs;
			Assert::AreEqual(load * 1000.0 / sourceHz, FrameCostMs(g, 0), 1e-9);
			return c;
		}

		// --- Look-ahead walk queues ----------------------------------------------

		struct QueuedFrame
		{
			bool cadenceRepeat = false;
		};
	}

	TEST_CLASS(RenderAheadPlannerTests)
	{
	public:
		// Chained frames (B's first vsync = A's nextFirstVsync, film time += P_s, the
		// latency floor fixed) on every source/display pair with at least one refresh
		// per frame: each frame owns floor or ceil of the ratio, the average is the
		// ratio, phases are in [0,1), even cadences shift by exactly k/N, every render
		// slot's shift is s*delta and no interval exceeds DXGI's 4.
		TEST_METHOD(ChainedRefreshCountsAndPhases)
		{
			int pairs = 0;
			for (double sourceHz : kSources)
				for (double displayHz : kDisplays)
				{
					const double ratio = displayHz / sourceHz;
					if (ratio < 1.0 - 1e-9)
						continue;   // below one refresh per frame: the queue trim drops frames, not the planner
					++pairs;
					const std::wstring what = Name(sourceHz, displayHz);
					const double Ps = 1.0 / sourceHz, Pd = 1.0 / displayHz, L = 0.050, film0 = 1000.0;
					FrameInput in = Input(sourceHz, displayHz, film0, 0.0, L);
					const int lo = static_cast<int>(std::floor(ratio + 1e-9));
					const int hi = static_cast<int>(std::ceil(ratio - 1e-9));
					const int even = in.evenCycle;
					// A steady chain: A's own refresh 0.37 refresh after phase 0.
					in.firstVsync = film0 + L + in.lead + 0.37 * Pd;
					const int frames = 20000;
					long long total = 0;
					for (int i = 0; i < frames; ++i)
					{
						in.filmTime = film0 + i * Ps;
						const FramePlan plan = PlanFrame(in);
						Assert::IsTrue(plan.valid, what.c_str());
						Assert::IsTrue(plan.refreshes == lo || plan.refreshes == hi, (what + L": refreshes").c_str());
						Assert::AreEqual(static_cast<size_t>(plan.refreshes - 1), plan.slots.size(), what.c_str());
						// A phase within the planner's 1e-9 of 1 belongs to B (phase 0).
						Assert::IsTrue(plan.phi0 >= -1e-8 && plan.phi0 < Pd / Ps + 1e-9, (what + L": phi0").c_str());
						double previous = plan.phi0;
						for (size_t k = 0; k < plan.slots.size(); ++k)
						{
							const Slot& slot = plan.slots[k];
							Assert::AreEqual(in.firstVsync + (k + 1) * Pd, slot.vsync, 1e-9, what.c_str());
							Assert::IsTrue(slot.delta > previous && slot.delta < 1.0, (what + L": phase").c_str());
							previous = slot.delta;
							if (even > 0)
								Assert::AreEqual(static_cast<float>(1.0 * (k + 1) / even), slot.shift, (what + L": k/N").c_str());
							else
								Assert::AreEqual(static_cast<float>(slot.delta), slot.shift, 1e-6f, (what + L": s*delta").c_str());
						}
						Assert::IsTrue(plan.rendered <= in.maxExtras, what.c_str());
						if (plan.refreshes - 1 <= in.maxExtras)
							Assert::AreEqual(plan.refreshes - 1, plan.rendered, (what + L": every owned refresh renders").c_str());
						Assert::AreEqual(0, plan.dropped, what.c_str());
						CheckIntervals(plan, what);
						total += plan.refreshes;
						in.firstVsync = plan.nextFirstVsync;
					}
					Assert::AreEqual(frames * ratio, static_cast<double>(total), 1.0 + 1e-6, (what + L": average").c_str());
				}
			Assert::IsTrue(pairs >= 50);
		}

		// Below one refresh per source frame each frame owns its own refresh only.
		TEST_METHOD(BelowOneRefreshPerFrameOwnsOneRefresh)
		{
			for (double sourceHz : kSources)
				for (double displayHz : kDisplays)
				{
					if (displayHz / sourceHz >= 1.0 - 1e-9)
						continue;
					FrameInput in = Input(sourceHz, displayHz, 10.0, 10.0 + 0.05 + 0.3 / displayHz, 0.05);
					const FramePlan plan = PlanFrame(in);
					Assert::IsTrue(plan.valid);
					Assert::AreEqual(1, plan.refreshes, Name(sourceHz, displayHz).c_str());
					Assert::IsTrue(plan.slots.empty());
					Assert::AreEqual(1, plan.nextInterval);
				}
		}

		// A restart: A's own present lands at film time + L (the floor measured
		// without the lead), so the lead is shown as holds of A (phase <= 0, shift 0,
		// re-presented where four holds in a row would need SyncInterval 5); B then
		// continues the steady chain at once.
		TEST_METHOD(RestartLeadAppearsAsHolds)
		{
			for (double sourceHz : kSources)
				for (double displayHz : kDisplays)
				{
					const double ratio = displayHz / sourceHz;
					if (ratio < 1.0 - 1e-9)
						continue;
					const std::wstring what = Name(sourceHz, displayHz);
					const double Ps = 1.0 / sourceHz, Pd = 1.0 / displayHz, L = 0.030, film0 = 50.0;
					FrameInput in = Input(sourceHz, displayHz, film0, film0 + L, L);
					const int leadRefreshes = static_cast<int>(std::round(in.lead / Pd));
					const FramePlan a = PlanFrame(in);
					Assert::IsTrue(a.valid, what.c_str());
					int holds = 0;
					for (const Slot& slot : a.slots)
					{
						if (slot.vsync - film0 - L - in.lead > 1e-9)
							continue;
						// Before or at A's time: no warp (a hold, or A again).
						Assert::AreEqual(0.0f, slot.shift, (what + L": lead slot shift").c_str());
						++holds;
					}
					Assert::AreEqual(leadRefreshes, holds, (what + L": lead holds").c_str());
					CheckIntervals(a, what);
					in.filmTime = film0 + Ps;
					in.firstVsync = a.nextFirstVsync;
					const FramePlan b = PlanFrame(in);
					Assert::IsTrue(b.phi0 >= -1e-9 && b.phi0 < Pd / Ps + 1e-9, (what + L": B continues the chain").c_str());
					CheckIntervals(b, what);
				}
		}

		// The drops (lateness and the ladder): the smallest s*delta first, and only
		// while every present still fits in SyncInterval 4.
		TEST_METHOD(DropsTakeTheSmallestShiftFirst)
		{
			// 24p on 60 Hz, a frame owning three refreshes (phases phi0, +0.4, +0.8).
			FrameInput in = Input(24.0, 60.0, 0.0, 0.0, 0.0);
			in.lead = 0.0;
			in.firstVsync = 0.1 / 24.0;
			FramePlan full = PlanFrame(in);
			Assert::AreEqual(3, full.refreshes);
			Assert::AreEqual(2, full.rendered);
			in.dropExtras = 1;
			FramePlan one = PlanFrame(in);
			Assert::AreEqual(1, one.dropped);
			Assert::IsTrue(one.slots[0].dropped && !one.slots[0].render, L"the smaller shift goes");
			Assert::IsTrue(one.slots[1].render);
			Assert::AreEqual(2, one.slots[1].interval);
			Assert::AreEqual(1, one.nextInterval);
			in.dropExtras = 16;   // the gate's hold
			FramePlan hold = PlanFrame(in);
			Assert::AreEqual(2, hold.dropped);
			Assert::AreEqual(0, hold.rendered);
			Assert::AreEqual(3, hold.nextInterval);

			// 24p on 144 Hz (five extras at k/6): the fourth drop cannot take slot 4
			// (five refreshes without a present), so it takes slot 5; a fifth fits nowhere.
			FrameInput six = Input(24.0, 144.0, 0.0, 0.0, 0.0);
			six.lead = 0.0;
			six.firstVsync = 0.1 / 144.0;
			six.dropExtras = 5;
			FramePlan p = PlanFrame(six);
			Assert::AreEqual(6, p.refreshes);
			Assert::AreEqual(4, p.dropped);
			Assert::IsTrue(p.slots[0].dropped && p.slots[1].dropped && p.slots[2].dropped && p.slots[4].dropped);
			Assert::IsTrue(p.slots[3].render);
			Assert::AreEqual(4, p.slots[3].interval);
			Assert::AreEqual(2, p.nextInterval);
			CheckIntervals(p, L"24 on 144 drop 5");
		}

		TEST_METHOD(SwapchainDepthLeadAndQueueCredit)
		{
			Assert::AreEqual(3, SwapchainBuffers(1.0));
			Assert::AreEqual(3, SwapchainBuffers(1.001));
			Assert::AreEqual(4, SwapchainBuffers(2.0));
			Assert::AreEqual(5, SwapchainBuffers(2.5));
			Assert::AreEqual(6, SwapchainBuffers(6.0));
			Assert::AreEqual(6, SwapchainBuffers(0.0));
			Assert::AreEqual(6, SwapchainBuffers(std::numeric_limits<double>::infinity()));
			Assert::AreEqual(0, MaxExtras(1.0));
			Assert::AreEqual(0, MaxExtras(1.001));
			Assert::AreEqual(1, MaxExtras(1.25));
			Assert::AreEqual(1, MaxExtras(2.0));
			Assert::AreEqual(2, MaxExtras(2.5));
			Assert::AreEqual(5, MaxExtras(6.0));
			Assert::AreEqual(2.0 / 60.0, PlannedLead(1.0 / 24.0, 1.0 / 60.0), 1e-12);
			Assert::AreEqual(0.0, PlannedLead(1.0 / 60.0, 1.0 / 60.0), 1e-12);
			// floor(lead / P_s) (bug hunt 05 M4): a 33 ms lead at 24/60 gives back no whole frame.
			Assert::AreEqual<size_t>(0, QueueCredit(2.0 / 60.0, 1.0 / 24.0, 6));
			Assert::AreEqual<size_t>(1, QueueCredit(1.0 / 24.0, 1.0 / 24.0, 6), L"a whole frame's lead");
			Assert::AreEqual<size_t>(1, QueueCredit(1.9 / 24.0, 1.0 / 24.0, 6));
			Assert::AreEqual<size_t>(0, QueueCredit(0.0, 1.0 / 24.0, 6));
			Assert::AreEqual<size_t>(0, QueueCredit(2.0 / 60.0, 1.0 / 24.0, 2));
			Assert::AreEqual<size_t>(1, QueueCredit(0.5, 1.0 / 24.0, 3), L"never below 2 queued frames");
		}
	};

	// Bug hunt 05 H1/H2/M3: the planner as the renderer drives it (FirstVsync, a restart's
	// Break, L at the anchor, PlanFrame, Commit; a hold-only frame committed when it fits)
	// over thousands of frames with deterministic arrival jitter, on measured-looking
	// rates. The average refreshes per frame is the ratio (H1: the floor ratcheted on
	// every inexact cadence), L stays bounded, and on a whole ratio no frame owns n+1 or
	// n-1 refreshes because of jitter (H2), hold-only frames included (M3).
	TEST_CLASS(RenderAheadJitterSimulationTests)
	{
	public:
		struct ChainResult
		{
			int frames = 0;
			long long refreshes = 0;   // chained frames' refreshes (restart frames excluded)
			int chained = 0;
			int restarts = 0;
			int holdsCommitted = 0;
			int holdsBroken = 0;
			int offByOne = 0;          // whole ratio: chained frames not owning exactly n
			double minL = 1e9, maxL = -1e9;
		};

		static ChainResult RunChain(double sourceHz, double displayHz, int frames, double jitter, int holdEvery,
			unsigned seed)
		{
			ChainResult r;
			const double Ps = 1.0 / sourceHz, Pd = 1.0 / displayHz;
			const double ratio = DejudderPolicy::CadenceRatio(sourceHz, displayHz);
			const double v0 = 0.37 * Pd;          // the display's vsync grid
			const double call = 0.4 * Ps;         // arrival to A's present returning
			const int maxExtras = DejudderPolicy::MaxExtras(ratio);
			const double lead = PlannedLead(Ps, Pd);
			const double maxAhead = lead + (static_cast<int>(kQueuedFrameLatency) + 1) *
				std::ceil(ratio - kTolerance) * Pd;
			const bool whole = std::abs(ratio - std::round(ratio)) < 1e-6;
			const int n = static_cast<int>(std::round(ratio));
			uint32_t state = seed;
			auto uniform = [&state]()
			{
				state = state * 1664525u + 1013904223u;   // deterministic LCG
				return static_cast<double>(state >> 8) / static_cast<double>(1u << 24) * 2.0 - 1.0;
			};
			Schedule schedule;
			for (int i = 0; i < frames; ++i)
			{
				const double film = 10.0 + i * Ps + jitter * uniform();
				const double now = film + call;
				bool restart = false, behind = false;
				const double first = schedule.FirstVsync(now, Pd, v0, restart, behind, maxAhead);
				if (restart)
				{
					schedule.Break();
					++r.restarts;
				}
				const double L = schedule.AnchorLatency(restart, first, film);
				r.minL = std::min(r.minL, L);
				r.maxL = std::max(r.maxL, L);
				const bool hold = holdEvery > 0 && i % holdEvery == holdEvery - 1;
				FrameInput in;
				in.filmTime = film;
				in.sourcePeriod = Ps;
				in.displayPeriod = Pd;
				in.firstVsync = first;
				in.latencyFloor = L;
				in.lead = lead;
				in.strength = hold ? 0.0 : 1.0;
				in.evenCycle = DejudderPolicy::EvenCycle(ratio);
				in.maxExtras = maxExtras;
				in.dropExtras = hold ? 0 : schedule.TakeLateDrops() + (behind ? 1 : 0);
				in.arrivalJitter = schedule.NoteArrival(film, Ps);
				const FramePlan plan = PlanFrame(in);
				Assert::IsTrue(plan.valid);
				if (hold)
				{
					// As the renderer: committed when nothing must be rendered, else the chain ends.
					if (plan.rendered == 0 && IntervalsFit(plan))
						++r.holdsCommitted;
					else
					{
						++r.holdsBroken;
						schedule.Break();
						continue;
					}
				}
				else
				{
					Assert::IsTrue(IntervalsFit(plan));
					if (!restart)
						Assert::IsTrue(plan.rendered <= maxExtras);
				}
				schedule.Commit(plan.nextFirstVsync, {});
				if (!restart)
				{
					++r.chained;
					r.refreshes += plan.refreshes;
					// After the jitter estimate's first second (it starts at kTolerance).
					if (whole && plan.refreshes != n && i >= static_cast<int>(sourceHz))
						++r.offByOne;
				}
			}
			r.frames = frames;
			return r;
		}

		TEST_METHOD(AverageIsTheRatioAndLatencyStaysBounded)
		{
			const double sources[] = { 24000.0 / 1001.0, 24.0, 25.0, 30000.0 / 1001.0, 30.0 };
			const double displays[] = { 50.0, 60000.0 / 1001.0, 60.0, 120.0, 144.0 };
			const double jitter = 0.0005;   // +-0.5 ms arrival jitter
			const int frames = 6000;
			for (int holds = 0; holds < 2; ++holds)
				for (double sourceHz : sources)
					for (double displayHz : displays)
					{
						const double ratio = displayHz / sourceHz;
						const double Pd = 1.0 / displayHz, Ps = 1.0 / sourceHz;
						const ChainResult r = RunChain(sourceHz, displayHz, frames, jitter, holds ? 37 : 0, 11u);
						const std::wstring what = Name(sourceHz, displayHz) + (holds ? L" (holds)" : L"");
						const double average = static_cast<double>(r.refreshes) / std::max(1, r.chained);
						wchar_t line[320];
						swprintf_s(line, L"%s: ratio %.6f average %.6f restarts %d L %.3f..%.3f ms off-by-one %d holds %d/%d",
							what.c_str(), ratio, average, r.restarts, r.minL * 1000.0, r.maxL * 1000.0, r.offByOne,
							r.holdsCommitted, r.holdsBroken);
						Logger::WriteMessage(line);
						Assert::IsTrue(r.chained > frames / 2, (what + L": chained").c_str());
						// The average: the ratio within a few refreshes over the whole run
						// (each restart moves the chain by at most the lead and a refresh).
						const double slack = (2.0 + ratio) * (1 + r.restarts + r.holdsBroken);
						Assert::AreEqual(ratio, average, slack / r.chained, (what + L": average").c_str());
						// L bounded: the anchor's latency (call + at most a refresh), however long the run.
						Assert::IsTrue(r.maxL - r.minL <= Pd + 2.0 * jitter + 1e-9, (what + L": L spread").c_str());
						Assert::IsTrue(r.maxL <= 0.4 * Ps + Pd + jitter + 1e-9, (what + L": L bound").c_str());
						if (holds == 0)
							Assert::AreEqual(1, r.restarts, (what + L": one anchor").c_str());
						// A whole ratio: every chained frame owns exactly n (H2).
						if (std::abs(ratio - std::round(ratio)) < 1e-6)
							Assert::AreEqual(0, r.offByOne, (what + L": n+-1 split").c_str());
						if (holds && std::ceil(ratio - 1e-9) <= kMaxSyncInterval)   // every frame fits a hold-only plan
							Assert::AreEqual(0, r.holdsBroken, (what + L": hold-only frames continue the chain").c_str());
					}
		}

		// A jitter larger than the tolerance still never ratchets: it may split a whole
		// ratio, but the average stays the ratio and L never moves without a restart.
		TEST_METHOD(LargeJitterDoesNotRatchet)
		{
			const double rates[][2] = { { 24000.0 / 1001.0, 60.0 }, { 30000.0 / 1001.0, 60.0 },
				{ 25.0, 60.0 }, { 24000.0 / 1001.0, 60000.0 / 1001.0 }, { 30.0, 60.0 } };
			for (const auto& rate : rates)
			{
				const ChainResult r = RunChain(rate[0], rate[1], 3000, 0.002, 0, 5u);
				const double ratio = rate[1] / rate[0];
				const double average = static_cast<double>(r.refreshes) / std::max(1, r.chained);
				const std::wstring what = Name(rate[0], rate[1]);
				Assert::AreEqual(ratio, average, (2.0 + ratio) * (1 + r.restarts) / r.chained, (what + L": average").c_str());
				Assert::IsTrue(r.maxL - r.minL <= 1.0 / rate[1] + 0.004 + 1e-9, (what + L": L bounded").c_str());
			}
		}

		// L: fixed at a restart, kept by chained frames and by corrections, re-anchored
		// by the next restart.
		TEST_METHOD(AnchorLatencyMovesOnlyAtARestart)
		{
			Schedule schedule;
			Assert::IsFalse(schedule.Anchored());
			Assert::AreEqual(0.025, schedule.AnchorLatency(false, 1.025, 1.0), 1e-12, L"the first frame anchors");
			Assert::AreEqual(0.025, schedule.AnchorLatency(false, 2.100, 2.0), 1e-12, L"chained: kept");
			// The first observation after a new anchor re-anchors only (bug hunt 05 M2).
			schedule.Commit(2.9, { { 1u, 2.8 } });
			Assert::IsFalse(schedule.Observe(1u, 2.8 + 2.0 / 60.0, 1.0 / 60.0), L"first after the anchor: re-anchor");
			Assert::AreEqual(0.025, schedule.AnchorLatency(false, 2.9 + 2.0 / 60.0, 2.8), 1e-12, L"a re-anchor keeps L");
			schedule.Commit(3.0, { { 2u, 2.9 } });
			Assert::IsTrue(schedule.Observe(2u, 2.9 + 2.0 / 60.0, 1.0 / 60.0), L"late: the chain moves");
			Assert::AreEqual(0.025, schedule.AnchorLatency(false, 3.0 + 2.0 / 60.0, 2.9), 1e-12, L"a correction keeps L");
			Assert::AreEqual(0.031, schedule.AnchorLatency(true, 4.031, 4.0), 1e-12, L"a restart re-anchors");
			// A re-anchor after a backlog flush takes the lead off: A's own refresh at phase 0.
			const double Ps = 1001.0 / 24000.0, Pd = 1.0 / 60.0, lead = PlannedLead(Ps, Pd);
			const double L = schedule.AnchorLatency(true, 5.2, 5.0, lead);
			Assert::AreEqual(0.2 - lead, L, 1e-12, L"without the lead");
			FrameInput in;
			in.filmTime = 5.0; in.sourcePeriod = Ps; in.displayPeriod = Pd; in.firstVsync = 5.2;
			in.latencyFloor = L; in.lead = lead; in.strength = 1.0; in.maxExtras = MaxExtras(Ps / Pd);
			const FramePlan plan = PlanFrame(in);
			Assert::AreEqual(0.0, plan.phi0, 1e-9, L"no lead hold");
			Assert::IsTrue(plan.slots.size() >= 1 && plan.slots[0].render, L"the first refresh after A's own is an extra");
			schedule.Reset();
			Assert::IsFalse(schedule.Anchored());
		}

		// H2 at the planner: a whole ratio's frame with phases moved by less than the
		// tolerance either way owns exactly n refreshes, its extras at k/N.
		TEST_METHOD(WholeRatioToleratesSmallPhaseShifts)
		{
			const double pairs[][2] = { { 30.0, 60.0 }, { 25.0, 50.0 }, { 30.0, 120.0 }, { 24.0, 120.0 },
				{ 60.0, 120.0 }, { 30000.0 / 1001.0, 60000.0 / 1001.0 } };
			for (const auto& pr : pairs)
			{
				const double Ps = 1.0 / pr[0], Pd = 1.0 / pr[1];
				const int n = static_cast<int>(std::round(Ps / Pd));
				for (double shift : { -0.9, -0.5, -0.1, 0.0, 0.1, 0.5, 0.9 })
				{
					FrameInput in = Input(pr[0], pr[1], 100.0, 0.0, 0.020);
					in.firstVsync = 100.0 + 0.020 + in.lead;
					in.filmTime = 100.0 + shift * kTolerance * Pd;   // within the tolerance
					const FramePlan plan = PlanFrame(in);
					const std::wstring what = Name(pr[0], pr[1]) + L" shift " + std::to_wstring(shift);
					Assert::AreEqual(n, plan.refreshes, what.c_str());
					Assert::IsTrue(plan.phi0 >= 0.0, (what + L": phi0 near 0 counts as 0").c_str());
					for (size_t k = 0; k < plan.slots.size(); ++k)
						if (plan.slots[k].render)
							Assert::AreEqual(static_cast<float>(1.0 * (k + 1) / n), plan.slots[k].shift, 1e-6f, (what + L": k/N").c_str());
					Assert::AreEqual(std::min(n - 1, in.maxExtras), plan.rendered, what.c_str());
				}
			}
		}
	};

	TEST_CLASS(RenderAheadScheduleTests)
	{
	public:
		// A present shown a refresh late: Observe reports it, the chain and the
		// pending presents move by a refresh, TakeLateDrops asks one drop of the next
		// frame (once), and that frame drops its smallest s*delta.
		TEST_METHOD(LateFrameDropsOneExtra)
		{
			const double Pd = 1.0 / 60.0, grid = 0.995;
			Schedule schedule;
			bool restart = false, behind = false;
			const double v = schedule.FirstVsync(1.0, Pd, grid, restart, behind);
			Assert::IsTrue(restart && !behind);
			Assert::AreEqual(grid + Pd, v, 1e-12, L"on the vsync grid");
			schedule.Commit(v + 3 * Pd, { { 1u, v }, { 2u, v + Pd }, { 3u, v + 2 * Pd } });
			Assert::IsFalse(schedule.Observe(1u, v, Pd));
			Assert::IsFalse(schedule.Observe(2u, v + Pd + 0.4 * Pd, Pd), L"under half a refresh is on time");
			Assert::AreEqual(0, schedule.TakeLateDrops());
			Assert::IsTrue(schedule.Observe(3u, v + 3 * Pd, Pd));
			Assert::AreEqual(v + 4 * Pd, schedule.NextVsync(), 1e-12, L"the chain moves by the lateness");
			Assert::AreEqual(1, schedule.TakeLateDrops());
			Assert::AreEqual(0, schedule.TakeLateDrops(), L"consumed");

			// The next frame (24p on 60 Hz, three refreshes) drops one extra: the smaller.
			FrameInput in = Input(24.0, 60.0, 0.0, 0.0, 0.0);
			in.lead = 0.0;
			in.firstVsync = 0.1 / 24.0;
			in.dropExtras = 1;
			const FramePlan plan = PlanFrame(in);
			Assert::AreEqual(1, plan.dropped);
			Assert::AreEqual(1, plan.rendered);
			Assert::IsTrue(plan.slots[0].dropped);
			Assert::IsTrue(plan.slots[0].shift < plan.slots[1].shift);
		}

		TEST_METHOD(SkippedIdsAndLaterPendingMoveWithTheChain)
		{
			const double Pd = 1.0 / 60.0;
			Schedule schedule;
			schedule.Commit(0.8, { { 9u, 0.85 } });
			Assert::IsFalse(schedule.Observe(9u, 0.85, Pd), L"the anchor, on time");
			schedule.Commit(1.0, { { 10u, 0.9 }, { 11u, 0.9 + Pd }, { 12u, 0.9 + 2 * Pd } });
			Assert::IsTrue(schedule.Observe(10u, 0.9 + 2 * Pd, Pd), L"two refreshes late");
			Assert::AreEqual(1.0 + 2 * Pd, schedule.NextVsync(), 1e-12);
			// 11 now expected at 0.9 + 3 Pd: on time there.
			Assert::IsFalse(schedule.Observe(11u, 0.9 + 3 * Pd, Pd));
			Assert::AreEqual<size_t>(1, schedule.Pending());
			// An id DXGI skipped (12 never reported) is dropped when 13 is seen.
			schedule.Commit(1.1, { { 13u, 1.05 } });
			Assert::IsFalse(schedule.Observe(13u, 1.05, Pd));
			Assert::AreEqual<size_t>(0, schedule.Pending());
		}

		// Render-ahead follow-up 2026-10-17: a present shown earlier than planned means the
		// chain ran ahead of the screen; it moves back (not late, no drop).
		TEST_METHOD(EarlyShownPresentMovesTheChainBack)
		{
			const double Pd = 1.0 / 60.0;
			Schedule schedule;
			schedule.Commit(1.0, { { 20u, 0.9 }, { 21u, 0.9 + Pd } });
			Assert::IsFalse(schedule.Observe(20u, 0.9 - 0.4 * Pd, Pd), L"under half a refresh early: no change");
			Assert::AreEqual(1.0, schedule.NextVsync(), 1e-12);
			Assert::IsFalse(schedule.Observe(21u, 0.9 - 2 * Pd, Pd), L"early is never late");
			Assert::AreEqual(1.0 - 3 * Pd, schedule.NextVsync(), 1e-12, L"the chain moves back by the difference");
			Assert::AreEqual(0, schedule.TakeLateDrops());
			Assert::AreEqual(1ull, schedule.EarlyCorrections());
		}

		// A chain further ahead than any queued present can land restarts (not behind).
		TEST_METHOD(FirstVsyncChainTooFarAheadRestarts)
		{
			const double Pd = 1.0 / 60.0;
			Schedule schedule;
			schedule.Commit(1.5, {});
			bool restart = false, behind = true;
			Assert::AreEqual(1.5, schedule.FirstVsync(1.0, Pd, 0.0, restart, behind));
			Assert::IsTrue(!restart && !behind, L"no bound: the chain");
			Assert::AreEqual(1.5, schedule.FirstVsync(1.0, Pd, 0.0, restart, behind, 0.6));
			Assert::IsTrue(!restart, L"within the bound: the chain");
			const double v = schedule.FirstVsync(1.0, Pd, 0.995, restart, behind, 0.2);
			Assert::IsTrue(restart && !behind, L"beyond the bound: a restart, not late");
			Assert::AreEqual(0.995 + Pd, v, 1e-12, L"on the vsync grid");
		}

		TEST_METHOD(FirstVsyncChainBehindAndBreak)
		{
			const double Pd = 1.0 / 50.0;
			Schedule schedule;
			schedule.Commit(2.0, {});
			bool restart = true, behind = true;
			Assert::AreEqual(2.0, schedule.FirstVsync(1.97, Pd, 1.0, restart, behind));
			Assert::IsTrue(!restart && !behind, L"ahead of the chain: the chain");
			Assert::AreEqual(2.0, schedule.FirstVsync(2.0 + 0.2 * Pd, Pd, 1.0, restart, behind));
			Assert::IsTrue(!restart && !behind, L"within a quarter refresh: still the chain");
			const double v = schedule.FirstVsync(2.0 + 0.3 * Pd, Pd, 1.0, restart, behind);
			Assert::IsTrue(restart && behind, L"the chain's refresh has passed: late");
			Assert::AreEqual(2.0 + Pd, v, 1e-9, L"the next refresh on the grid");
			schedule.Break();
			Assert::IsFalse(schedule.Active());
			schedule.FirstVsync(5.0, Pd, 1.0, restart, behind);
			Assert::IsTrue(restart && !behind, L"a break restarts without a late");
		}

		// Open loop (no statistics, gridVsync 0): the chain is never corrected, but it
		// stays stable - one restart, no late reports, and the real vsync of each of
		// A's presents keeps one constant offset from the chain (no drift).
		TEST_METHOD(OpenLoopKeepsAStableChain)
		{
			const double rates[][2] = { { 24.0, 60.0 }, { 24.0, 30.0 }, { 30.0, 60.0 },
				{ 24000.0 / 1001.0, 60000.0 / 1001.0 }, { 25.0, 50.0 }, { 24.0, 144.0 } };
			for (const auto& rate : rates)
			{
				SimConfig c = AtLoad(rate[0], rate[1], 0.70, 4.0, 1.0);
				c.openLoop = true;
				c.seconds = 120.0;
				c.seed = 7;
				const SimResult r = Simulate(c);
				const std::wstring what = Name(rate[0], rate[1]);
				Assert::AreEqual(1, r.restarts, (what + L": restarts").c_str());
				Assert::AreEqual(0, r.lateObserved, what.c_str());
				Assert::AreEqual(0, r.dropped, what.c_str());
				Assert::IsTrue(r.maxError - r.minError < 1e-6, (what + L": constant offset").c_str());
				Assert::IsTrue(r.minError >= -1e-9 && r.maxError < 1.0 / rate[1], (what + L": within a refresh").c_str());
			}
		}
	};

	TEST_CLASS(RenderAheadGateTests)
	{
	public:
		TEST_METHOD(ResolveGateAndRefreshRule)
		{
			Assert::IsTrue(ResolveGate("period", false) == GateMode::Refresh, L"period only with render_ahead");
			Assert::IsTrue(ResolveGate("refresh", false) == GateMode::Refresh);
			Assert::IsTrue(ResolveGate("refresh", true) == GateMode::Refresh);
			Assert::IsTrue(ResolveGate("period", true) == GateMode::Period);
			Assert::IsTrue(ResolveGate("", true) == GateMode::Period);
			// Exactly the rule before render-ahead: workMs + 4 > the refresh in ms.
			for (double hz : kDisplays)
				for (double work = 0.0; work < 40.0; work += 0.01)
					Assert::AreEqual(work + 4.0 > 1000.0 * (1.0 / hz), RefreshGateHolds(work, 1.0 / hz));
			Assert::IsFalse(RefreshGateHolds(12.66, 1.0 / 60.0));
			Assert::IsTrue(RefreshGateHolds(12.67, 1.0 / 60.0));
		}

		TEST_METHOD(CostWindowP95)
		{
			CostWindow w;
			Assert::AreEqual(0.0, w.P95());
			for (int i = 1; i <= 100; ++i)
				w.Add(i * 0.01, static_cast<double>(i));
			Assert::AreEqual(95.0, w.P95());
			w.Add(1.0, -1.0);
			w.Add(1.0, std::numeric_limits<double>::quiet_NaN());
			Assert::AreEqual<size_t>(100, w.Count(), L"invalid samples are ignored");
			w.Add(5.505, 1.0);   // the first 50 are older than 5 s now
			Assert::AreEqual<size_t>(51, w.Count());
			Assert::AreEqual(98.0, w.P95(), L"{1, 51..100}: the 49th of 51");
		}

		// Laptop numbers (design): 24p on 60 Hz, N 27, X 7, E 2.
		TEST_METHOD(BudgetsPerSourcePeriod)
		{
			GateInput g;
			g.sourcePeriod = 1.0 / 24.0;
			g.displayPeriod = 1.0 / 60.0;
			g.costs.newFrameMs = 27.0;
			g.costs.extraMs = 7.0;
			g.costs.estimateMs = 2.0;
			Assert::AreEqual(1.5, ExtrasPerFrame(2.5, 0), 1e-12);
			Assert::AreEqual(0.5, ExtrasPerFrame(2.5, 1), 1e-12);
			Assert::AreEqual(0.0, ExtrasPerFrame(2.5, 2), 1e-12);
			Assert::AreEqual(1.0, ExtrasPerFrame(2.0, 0), 1e-12);
			Assert::AreEqual(0.25, ExtrasPerFrame(1.25, 0), 1e-12);
			Assert::AreEqual(0.0, ExtrasPerFrame(1.0, 0), 1e-12);
			Assert::AreEqual(27.0 + 2.0 + 1.5 * 7.0, FrameCostMs(g, 0), 1e-9);
			Assert::AreEqual(27.0 + 2.0 + 0.5 * 7.0, FrameCostMs(g, 2), 1e-9);
			Assert::AreEqual(27.0, FrameCostMs(g, HoldLevel(2)), 1e-9, L"no extras: no estimate either");
			Assert::IsFalse(Fits(g, 0, 0.85), L"40.5 ms > 0.85 x 41.7 ms");
			Assert::IsTrue(Fits(g, 2, 0.85));
			Assert::IsTrue(Fits(g, HoldLevel(2), 0.85));
			// L1 with a known cheaper extra.
			g.costs.extraCheaperMs = 4.0;
			Assert::AreEqual(27.0 + 2.0 + 1.5 * 4.0, FrameCostMs(g, 1), 1e-9);
			Assert::AreEqual(27.0 + 2.0 + 1.5 * 7.0, FrameCostMs(g, 0), 1e-9, L"L0 runs the extra as it is");
			Assert::IsFalse(Fits(g, 1, 0.85));   // 36 ms > 35.4
			Assert::IsTrue(Fits(g, 1, 0.90));
			// The single-frame check: N + X n <= (n + Q - 1) P_d, even with the average met.
			GateInput s = g;
			s.costs = GateCosts();
			s.costs.newFrameMs = 33.0;
			s.costs.extraMs = 0.5;
			s.queueDepth = 1;   // (2 + 1 - 1) x 16.7 = 33.3 < 33 + 2 x 0.5
			Assert::IsTrue(FrameCostMs(s, 0) + s.marginMs <= 0.85 * 1000.0 * s.sourcePeriod);
			Assert::IsFalse(Fits(s, 0, 0.85));
			s.queueDepth = 3;
			Assert::IsTrue(Fits(s, 0, 0.85));
			GateInput none = g;
			none.displayPeriod = 0.0;
			Assert::IsFalse(Fits(none, 0, 0.85));
		}

		TEST_METHOD(LadderOrder)
		{
			Assert::AreEqual(1, Gate::Down(0, true, 2));
			Assert::AreEqual(2, Gate::Down(0, false, 2), L"L1 skipped when not available");
			Assert::AreEqual(2, Gate::Down(1, true, 2));
			Assert::AreEqual(3, Gate::Down(2, true, 2));
			Assert::AreEqual(3, Gate::Down(3, true, 2), L"hold is the bottom");
			Assert::AreEqual(2, Gate::Down(0, false, 1), L"one extra: drop 1 = hold");
			Assert::AreEqual(2, HoldLevel(1));
			Assert::AreEqual(1, HoldLevel(0));
			Assert::AreEqual(2, Gate::Up(3, true));
			Assert::AreEqual(1, Gate::Up(2, true));
			Assert::AreEqual(0, Gate::Up(2, false), L"L1 skipped going up too");
			Assert::AreEqual(0, Gate::Up(1, true));
			Assert::AreEqual(0, Gate::Up(0, true));
			Assert::AreEqual(0, DropsAt(0));
			Assert::AreEqual(0, DropsAt(1));
			Assert::AreEqual(2, DropsAt(3));
			Assert::AreEqual(std::string("full"), LevelName(0, 2));
			Assert::AreEqual(std::string("hold"), LevelName(3, 2));
			Assert::AreEqual(std::string("drop 1 extra(s) per frame"), LevelName(2, 2));
			Assert::IsTrue(LevelName(1, 2).find("L1") == 0);
		}

		// Down after 2 s over budget (one step per 2 s), at once on a late frame; up
		// after 5 s under u - 0.10 and no sooner than 10 s after the last step down.
		TEST_METHOD(Hysteresis)
		{
			GateInput heavy;
			heavy.sourcePeriod = 1.0 / 24.0;
			heavy.displayPeriod = 1.0 / 60.0;
			heavy.costs.newFrameMs = 27.0;
			heavy.costs.extraMs = 7.0;
			heavy.costs.estimateMs = 2.0;
			GateInput light = heavy;
			light.costs.newFrameMs = 20.0;
			light.costs.extraMs = 4.0;
			light.costs.estimateMs = 1.0;
			auto at = [](int tenths) { return tenths / 10.0; };

			Gate gate;
			gate.Reset();
			for (int t = 0; t < 20; ++t)
				Assert::IsFalse(gate.Update(at(t), heavy, false).changed);
			GateChange down = gate.Update(at(20), heavy, false);
			Assert::IsTrue(down.changed);
			Assert::AreEqual(0, down.from);
			Assert::AreEqual(2, down.to, L"L1 not available: drop one");
			Assert::AreEqual(std::string("over budget for 2 s"), std::string(down.why));
			// Level 2 fits; the light load from 2.1 s: up only at 12.0 s (10 s after the
			// step down), although it has been under for 5 s since 7.1 s.
			for (int t = 21; t < 120; ++t)
				Assert::IsFalse(gate.Update(at(t), light, false).changed, std::to_wstring(t).c_str());
			GateChange up = gate.Update(at(120), light, false);
			Assert::IsTrue(up.changed);
			Assert::AreEqual(0, up.to);
			Assert::AreEqual(std::string("under budget for 5 s"), std::string(up.why));

			// Up waits 5 s under even long after the last step down.
			gate.Reset();
			GateChange late = gate.Update(0.0, light, true);
			Assert::IsTrue(late.changed);
			Assert::AreEqual(2, late.to);
			Assert::AreEqual(std::string("late frame"), std::string(late.why));
			for (int t = 1; t < 150; ++t)
				Assert::IsFalse(gate.Update(at(t), heavy, false).changed, L"level 2 fits the heavy load");
			for (int t = 150; t < 200; ++t)
				Assert::IsFalse(gate.Update(at(t), light, false).changed);
			Assert::IsTrue(gate.Update(at(200), light, false).changed, L"5 s under, 20 s after the down");

			// The whole ladder with L1: one step per 2 s, then hold.
			GateInput overload = heavy;
			overload.l1Available = true;
			overload.costs.newFrameMs = 60.0;
			gate.Reset();
			std::vector<int> levels;
			int lastStep = -100;
			for (int t = 0; t <= 100; ++t)
			{
				const GateChange c = gate.Update(at(t), overload, false);
				if (c.changed)
				{
					levels.push_back(c.to);
					// The over-budget clock starts again on the update after a step.
					Assert::IsTrue(levels.size() == 1 ? t == 20 : t - lastStep >= 20 && t - lastStep <= 22,
						L"a step every 2 s");
					lastStep = t;
				}
			}
			Assert::AreEqual<size_t>(3, levels.size());
			Assert::AreEqual(1, levels[0]);
			Assert::AreEqual(2, levels[1]);
			Assert::AreEqual(3, levels[2]);
			Assert::AreEqual(3, gate.Level());
			Assert::IsFalse(gate.Update(at(101), overload, true).changed, L"a late frame at hold changes nothing");
			// The cadence changes to one extra (24p on 30 Hz): the level clamps to its hold.
			GateInput thirty = overload;
			thirty.displayPeriod = 1.0 / 30.0;
			gate.Update(at(102), thirty, false);
			Assert::AreEqual(HoldLevel(1), gate.Level());
		}
	};

	TEST_CLASS(RenderAheadSchedulerSimulationTests)
	{
	public:
		// GPU work at 85% of the source period on average, +-30% jitter: no late frame
		// in ten minutes.
		TEST_METHOD(NoLateFramesAt85Percent)
		{
			const double rates[][2] = { { 24.0, 60.0 }, { 24.0, 30.0 }, { 30.0, 60.0 } };
			for (const auto& rate : rates)
				for (unsigned seed : { 1u, 2u, 3u })
				{
					SimConfig c = AtLoad(rate[0], rate[1], 0.85, 6.0, 1.5);
					c.seed = seed;
					const SimResult r = Simulate(c);
					const std::wstring what = Name(rate[0], rate[1]) + L" seed " + std::to_wstring(seed);
					Logger::WriteMessage((what + L": frames " + std::to_wstring(r.frames) + L", presents " +
						std::to_wstring(r.presents) + L", extras " + std::to_wstring(r.extras) + L", late " +
						std::to_wstring(r.late) + L"\n").c_str());
					Assert::AreEqual(0, r.late, (what + L": late").c_str());
					Assert::AreEqual(0, r.lateObserved, (what + L": observed late").c_str());
					Assert::AreEqual(0, r.dropped, (what + L": dropped").c_str());
					Assert::AreEqual(1, r.restarts, (what + L": restarts").c_str());
					const double ratio = rate[1] / rate[0];
					Assert::AreEqual(ExtrasPerFrame(ratio, 0), static_cast<double>(r.extras) / r.frames, 0.01,
						(what + L": full de-judder").c_str());
				}
		}

		// The simulation is not vacuous: overloaded (120%), frames are late, the
		// schedule sees it and extras are dropped.
		TEST_METHOD(OverloadIsDetected)
		{
			SimConfig c = AtLoad(24.0, 60.0, 1.20, 6.0, 1.5);
			c.seconds = 60.0;
			const SimResult r = Simulate(c);
			Assert::IsTrue(r.late > 0);
			Assert::IsTrue(r.lateObserved > 0);
			Assert::IsTrue(r.dropped > 0);
		}
	};

	TEST_CLASS(RenderAheadLookaheadWalkTests)
	{
	public:
		TEST_METHOD(LedDeeperThanActivePictureWalksMore)
		{
			const std::deque<QueuedFrame> queue(10);
			const auto walk = VpQueueRules::SelectLookaheadWalk(queue, 2, 5, 8);
			Assert::AreEqual<size_t>(6, walk.window.indices.size(), L"current + 5 for the LED");
			Assert::AreEqual<size_t>(5, walk.window.effectiveFutureFrames);
			Assert::AreEqual<size_t>(9, walk.window.availableFutureFrames);
			Assert::AreEqual<size_t>(3, walk.activePictureFrames, L"the active picture keeps current + 2");
			for (size_t i = 0; i < walk.window.indices.size(); ++i)
				Assert::AreEqual(i, walk.window.indices[i]);
			// Beyond the active picture's own cap.
			const auto deep = VpQueueRules::SelectLookaheadWalk(queue, 20, 9, 8);
			Assert::AreEqual<size_t>(10, deep.window.indices.size());
			Assert::AreEqual<size_t>(9, deep.activePictureFrames, L"active picture capped at 8 future frames");
		}

		TEST_METHOD(LedAloneWithActivePictureOff)
		{
			const std::deque<QueuedFrame> queue(10);
			const auto walk = VpQueueRules::SelectLookaheadWalk(queue, 0, 4, 8);
			Assert::AreEqual<size_t>(5, walk.window.indices.size());
			Assert::AreEqual<size_t>(0, walk.activePictureFrames);
			const auto none = VpQueueRules::SelectLookaheadWalk(queue, 0, 0, 8);
			Assert::IsTrue(none.window.indices.empty());
			Assert::AreEqual<size_t>(0, none.activePictureFrames);
		}

		TEST_METHOD(IdenticalToPreviewWhenLedNotDeeper)
		{
			std::deque<QueuedFrame> queue(12);
			queue[3].cadenceRepeat = true;
			queue[7].cadenceRepeat = true;
			for (size_t ap = 0; ap <= 10; ++ap)
				for (size_t led = 0; led <= std::min<size_t>(ap, 8); ++led)
				{
					const auto walk = VpQueueRules::SelectLookaheadWalk(queue, ap, led, 8);
					const auto preview = AlphaQueuePolicy::SelectActivePicturePreview(queue, ap, 8);
					Assert::AreEqual(preview.availableFutureFrames, walk.window.availableFutureFrames);
					Assert::AreEqual(preview.effectiveFutureFrames, walk.window.effectiveFutureFrames);
					Assert::IsTrue(preview.indices == walk.window.indices);
					Assert::AreEqual(preview.indices.size(), walk.activePictureFrames);
				}
		}

		TEST_METHOD(BoundedByQueuedFramesAndSkipsRepeats)
		{
			const std::deque<QueuedFrame> shortQueue(3);
			const auto bounded = VpQueueRules::SelectLookaheadWalk(shortQueue, 1, 6, 8);
			Assert::AreEqual<size_t>(3, bounded.window.indices.size());
			Assert::AreEqual<size_t>(2, bounded.window.availableFutureFrames);
			Assert::AreEqual<size_t>(2, bounded.activePictureFrames);

			const std::deque<QueuedFrame> queue = { { false }, { true }, { false }, { true }, { false }, { false }, { true }, { false } };
			const auto walk = VpQueueRules::SelectLookaheadWalk(queue, 1, 3, 8);
			Assert::AreEqual<size_t>(4, walk.window.indices.size());
			Assert::AreEqual<size_t>(0, walk.window.indices[0]);
			Assert::AreEqual<size_t>(2, walk.window.indices[1]);
			Assert::AreEqual<size_t>(4, walk.window.indices[2]);
			Assert::AreEqual<size_t>(5, walk.window.indices[3]);
			Assert::AreEqual<size_t>(4, walk.window.availableFutureFrames);
			Assert::AreEqual<size_t>(2, walk.activePictureFrames);

			std::deque<QueuedFrame> repeatedCurrent(6);
			repeatedCurrent.front().cadenceRepeat = true;
			const auto skipped = VpQueueRules::SelectLookaheadWalk(repeatedCurrent, 2, 4, 8);
			Assert::IsTrue(skipped.window.indices.empty(), L"a repeated current frame schedules no work");
			Assert::AreEqual<size_t>(0, skipped.activePictureFrames);
		}
	};

	TEST_CLASS(RenderAheadGapFillTests)
	{
	public:
		TEST_METHOD(GapFillPairRules)
		{
			using InterpolationTimeline::GapFillPair;
			for (uint32_t gap = 1; gap < static_cast<uint32_t>(InterpolationTimeline::kMaxSpanFrames); ++gap)
				Assert::IsTrue(GapFillPair(true, true, gap, true, false));
			Assert::IsFalse(GapFillPair(true, true, 0, true, false), L"a flush");
			Assert::IsFalse(GapFillPair(true, true, static_cast<uint32_t>(InterpolationTimeline::kMaxSpanFrames), true, false));
			Assert::IsFalse(GapFillPair(false, true, 1, true, false), L"no gap");
			Assert::IsFalse(GapFillPair(true, false, 1, true, false), L"interpolation_fill_gaps off");
			Assert::IsFalse(GapFillPair(true, true, 1, false, false), L"span out of range");
			Assert::IsFalse(GapFillPair(true, true, 1, true, true), L"low latency excluded");
		}

		// The pair is decided without interpolation; with interpolation off the
		// timeline presents it by itself, with interpolation on it is already presenting.
		TEST_METHOD(GapFillStandaloneRules)
		{
			using InterpolationTimeline::GapFillPair;
			using InterpolationTimeline::GapFillStandalone;
			const bool pair = GapFillPair(true, true, 2, true, false);
			Assert::IsTrue(GapFillStandalone(pair, false), L"interpolation off: standalone");
			Assert::IsFalse(GapFillStandalone(pair, true), L"interpolating already");
			Assert::IsFalse(GapFillStandalone(false, false));
			Assert::IsFalse(GapFillStandalone(GapFillPair(true, true, 2, true, true), false), L"low latency");
		}
	};

	TEST_CLASS(RenderAheadLedTests)
	{
	public:
		// The frame time is the predicted display time: a frame 100 ms ahead looks
		// 100 ms later to the module's frame clock (the period average moves by a
		// tenth of it); a constant lead keeps the wall clock's cadence; and the wall
		// clock bookkeeping (MsSinceLastFrame, the landing) is not moved.
		TEST_METHOD(BeginFrameAheadUsesThePredictedDisplayTime)
		{
			// P7-16 (05-#22): deterministic ManualClock replaces 30 ms wall-clock sleep.
			auto clock = std::make_shared<LedDrive::ManualClock>();
			LedDrive::LedDriveModule module{ LedDrive::ProjectorConfig(), LedDrive::LedDriveConfig(), {}, clock };
			const double initial = module.FramePeriodMs();
			module.BeginFrame(1);
			module.BeginFrameAhead(2, 100.0);
			const double after = module.FramePeriodMs();
			// Exact elapsed = 100.0 ms on deterministic clock -> period moves by 0.1 * (100 - initial).
			Assert::AreEqual(initial + 0.1 * (100.0 - initial), after, 1e-6);
			Assert::AreEqual(0.0, module.MsSinceLastFrame(), 1e-6, L"the wall clock is not moved ahead");
			clock->Advance(30.0);
			Assert::AreEqual(30.0, module.MsSinceLastFrame(), 1e-6);
			module.BeginFrameAhead(3, 100.0);
			const double steady = module.FramePeriodMs();
			// Constant lead keeps exact 30.0 ms wall cadence (not 130.0 ms).
			Assert::AreEqual(after + 0.1 * (30.0 - after), steady, 1e-6);
		}

		TEST_METHOD(NoAheadIsIdenticalToBeginFrame)
		{
			for (double ahead : { 0.0, -5.0, 1000.0, std::numeric_limits<double>::quiet_NaN() })
			{
				auto clock = std::make_shared<LedDrive::ManualClock>();
				LedDrive::LedDriveModule plain{ LedDrive::ProjectorConfig(), LedDrive::LedDriveConfig(), {}, clock };
				LedDrive::LedDriveModule queued{ LedDrive::ProjectorConfig(), LedDrive::LedDriveConfig(), {}, clock };
				for (uint64_t sequence = 1; sequence <= 4; ++sequence)
				{
					const LedDrive::CompensationGain a = plain.BeginFrame(sequence, 24.0);
					const LedDrive::CompensationGain b = queued.BeginFrameAhead(sequence, ahead, 24.0);
					Assert::AreEqual(a.active, b.active);
					Assert::AreEqual(a.gain, b.gain);
					Assert::AreEqual(plain.FramePeriodMs(), queued.FramePeriodMs(), 1e-9);
					clock->Advance(20.0);
				}
				Assert::AreEqual(plain.SourceFramePeriodMs(), queued.SourceFramePeriodMs(), 1e-9);
			}
		}

		// The lead applies to its own frame only: a later BeginFrame is on the wall clock.
		TEST_METHOD(AheadDoesNotCarryToTheNextFrame)
		{
			LedDrive::LedDriveModule module{ LedDrive::ProjectorConfig(), LedDrive::LedDriveConfig() };
			module.BeginFrameAhead(1, 200.0);
			const double before = module.FramePeriodMs();
			module.BeginFrame(2);   // its time is now: before the previous frame's, elapsed clamps to 1 ms
			const double after = module.FramePeriodMs();
			Assert::AreEqual(before + 0.1 * (1.0 - before), after, 1e-6);
		}
	};
	// Render-ahead without DXGI frame statistics (follow-up 2026-10-17): the open-loop
	// display-rate source selection, its lateness by QPC and the general display bounds
	// (the DWM rate used to be accepted only in 20..120 Hz). Rates swept, none fixed.
	TEST_CLASS(RenderAheadOpenLoopRateTests)
	{
	public:
		static OpenLoopDisplayRate::Candidates All(double hz)
		{
			OpenLoopDisplayRate::Candidates c;
			c.displayConfigHz = hz;
			c.dwmHz = hz;
			c.hostHz = hz;
			c.modeIntegerHz = std::floor(hz);
			c.cadenceHz = hz;
			return c;
		}

		TEST_METHOD(StatisticsAlwaysWin)
		{
			for (bool renderAhead : { false, true })
			{
				OpenLoopDisplayRate::Candidates c = All(60.0);
				c.statisticsHz = 59.94;
				const OpenLoopDisplayRate::Choice choice = OpenLoopDisplayRate::Select(c, renderAhead);
				Assert::AreEqual(59.94, choice.hz);
				Assert::IsTrue(choice.source == OpenLoopDisplayRate::Source::Statistics);
				Assert::IsFalse(choice.openLoop, L"closed loop");
			}
		}

		// render_ahead off: no fallback, so the old "timing not known: display rate" hold stays.
		TEST_METHOD(RenderAheadOffKeepsTheHold)
		{
			const OpenLoopDisplayRate::Choice choice = OpenLoopDisplayRate::Select(All(60.0), false);
			Assert::AreEqual(0.0, choice.hz);
			Assert::IsTrue(choice.source == OpenLoopDisplayRate::Source::None);
			Assert::IsFalse(choice.openLoop);
		}

		TEST_METHOD(OrderWithoutStatistics)
		{
			using S = OpenLoopDisplayRate::Source;
			const double hz = 60000.0 / 1001.0;
			OpenLoopDisplayRate::Candidates c = All(hz);
			c.dwmHz = 59.95;   // DWM's measured period: close to, not exactly, the mode
			// The old order (queue_timing_fixes off): the whole-Hz mode before the cadence.
			auto pick = [&]() { return OpenLoopDisplayRate::Select(c, true, false); };
			Assert::IsTrue(pick().source == S::DisplayConfig, L"the monitor's exact mode first");
			Assert::AreEqual(hz, pick().hz);
			Assert::IsTrue(pick().openLoop);
			c.displayConfigHz = 0.0;
			Assert::IsTrue(pick().source == S::Dwm, L"then DWM (agrees with the whole-Hz mode 59 within 2%)");
			Assert::AreEqual(59.95, pick().hz);
			c.dwmHz = 0.0;
			Assert::IsTrue(pick().source == S::Host, L"then the application's rate");
			c.hostHz = 0.0;
			Assert::IsTrue(pick().source == S::ModeInteger, L"then the whole-Hz mode");
			Assert::AreEqual(59.0, pick().hz);
			c.modeIntegerHz = 0.0;
			Assert::IsTrue(pick().source == S::VBlankCadence, L"then the vblank cadence");
			c.cadenceHz = 0.0;
			Assert::IsTrue(pick().source == S::None, L"nothing: no rate (the hold)");
			Assert::AreEqual(0.0, pick().hz);
		}

		// Mixed-rate desktop: DWM at another monitor's rate is skipped while this monitor's
		// mode is known; without a mode DWM is taken as it is.
		TEST_METHOD(DwmAtAnotherMonitorsRateIsSkipped)
		{
			using S = OpenLoopDisplayRate::Source;
			OpenLoopDisplayRate::Candidates c;
			c.dwmHz = 144.0;
			c.modeIntegerHz = 60.0;
			c.hostHz = 60.0;
			Assert::IsTrue(OpenLoopDisplayRate::Select(c, true).source == S::Host);
			c.hostHz = 0.0;
			Assert::IsTrue(OpenLoopDisplayRate::Select(c, true).source == S::ModeInteger);
			c.modeIntegerHz = 0.0;
			Assert::IsTrue(OpenLoopDisplayRate::Select(c, true).source == S::Dwm, L"no mode to disagree with");
			c.displayConfigHz = 143.856;
			Assert::IsTrue(OpenLoopDisplayRate::Select(c, true).source == S::DisplayConfig);
			c.displayConfigHz = 0.0;
			c.modeIntegerHz = 143.0;   // 144 vs 143: within 2%
			Assert::IsTrue(OpenLoopDisplayRate::Select(c, true).source == S::Dwm);
		}

		// Every source alone, across the general display range (no rate is special).
		TEST_METHOD(EachSourceAloneAcrossTheRange)
		{
			using S = OpenLoopDisplayRate::Source;
			const double rates[] = { 10.0, 23.976, 24.0, 30.0, 48.0, 50.0, 59.94, 60.0, 75.0, 90.0, 100.0, 119.88, 120.0,
				144.0, 165.0, 240.0, 360.0, 480.0, 500.0 };
			for (double hz : rates)
			{
				for (int which = 0; which < 5; ++which)
				{
					OpenLoopDisplayRate::Candidates c;
					(which == 0 ? c.displayConfigHz : which == 1 ? c.dwmHz : which == 2 ? c.hostHz :
						which == 3 ? c.modeIntegerHz : c.cadenceHz) = hz;
					const OpenLoopDisplayRate::Choice choice = OpenLoopDisplayRate::Select(c, true);
					const S expected = which == 0 ? S::DisplayConfig : which == 1 ? S::Dwm : which == 2 ? S::Host :
						which == 3 ? S::ModeInteger : S::VBlankCadence;
					Assert::IsTrue(choice.source == expected, (L"source at " + std::to_wstring(hz)).c_str());
					Assert::AreEqual(hz, choice.hz);
					Assert::IsTrue(choice.openLoop);
				}
			}
		}

		TEST_METHOD(OutOfBoundsCandidatesAreIgnored)
		{
			const double bad[] = { 0.0, -60.0, 9.99, 500.01, 1000.0, std::numeric_limits<double>::quiet_NaN(),
				std::numeric_limits<double>::infinity() };
			for (double hz : bad)
			{
				OpenLoopDisplayRate::Candidates c;
				c.statisticsHz = hz;
				c.displayConfigHz = hz;
				c.dwmHz = hz;
				c.hostHz = hz;
				c.modeIntegerHz = hz;
				c.cadenceHz = hz;
				Assert::IsTrue(OpenLoopDisplayRate::Select(c, true).source == OpenLoopDisplayRate::Source::None);
				c.cadenceHz = 75.0;
				Assert::AreEqual(75.0, OpenLoopDisplayRate::Select(c, true).hz, L"the next valid source");
			}
		}

		// The general display bounds: DisplayMode's floor to 500 Hz (the DWM rate was 20..120).
		TEST_METHOD(GeneralDisplayBoundsReplaceTheDwmWindow)
		{
			Assert::AreEqual(10.0, DisplayRefreshBounds::kMinimumHz);
			Assert::AreEqual(500.0, DisplayRefreshBounds::kMaximumHz);
			for (double hz = 20.0; hz <= 500.0; hz += 0.5)
				Assert::IsTrue(DisplayRefreshBounds::Accepts(hz), std::to_wstring(hz).c_str());
			for (double hz : { 10.0, 144.0, 165.0, 240.0, 360.0, 480.0, 500.0 })
				Assert::IsTrue(DisplayRefreshBounds::Accepts(hz));
			for (double hz : { 0.0, 9.999, 500.001, -1.0, std::numeric_limits<double>::quiet_NaN(),
				std::numeric_limits<double>::infinity() })
				Assert::IsFalse(DisplayRefreshBounds::Accepts(hz));
		}

		// The vblank cadence: the median interval, robust to a missed and a doubled wait.
		TEST_METHOD(VBlankCadenceMedian)
		{
			for (double hz : { 50.0, 60000.0 / 1001.0, 120.0, 144.0, 240.0 })
			{
				OpenLoopDisplayRate::VBlankCadence cadence;
				const double P = 1.0 / hz;
				double t = 100.0;
				cadence.Add(t);
				for (size_t i = 0; i + 1 < OpenLoopDisplayRate::VBlankCadence::kMinIntervals; ++i)
				{
					t += P;
					cadence.Add(t);
				}
				Assert::AreEqual(0.0, cadence.Hz(), L"too few intervals");
				std::mt19937 random(11);
				std::uniform_real_distribution<double> jitter(-0.03, 0.03);
				for (int i = 0; i < 40; ++i)
				{
					t += P * (i == 10 ? 2.0 : 1.0 + jitter(random));   // one missed vblank
					cadence.Add(t);
					if (i == 20)
					{
						t += 1e-5;   // a doubled wait
						cadence.Add(t);
					}
				}
				Assert::AreEqual(hz, cadence.Hz(), hz * 0.01, std::to_wstring(hz).c_str());
				cadence.Reset();
				Assert::AreEqual<size_t>(0, cadence.Count());
				Assert::AreEqual(0.0, cadence.Hz());
			}
		}

		// Open-loop lateness by QPC: more than one refresh after the planned vsync (the
		// open-loop grid may be up to a refresh off the real vsyncs).
		TEST_METHOD(LateRefreshesByPresentReturn)
		{
			for (double hz : { 24.0, 50.0, 60.0, 144.0 })
			{
				const double P = 1.0 / hz, v = 10.0;
				Assert::AreEqual(0, OpenLoopDisplayRate::LateRefreshes(v - 3.0 * P, v, P), L"queued ahead");
				Assert::AreEqual(0, OpenLoopDisplayRate::LateRefreshes(v + 0.9 * P, v, P));
				Assert::AreEqual(0, OpenLoopDisplayRate::LateRefreshes(v + P, v, P), L"one refresh: grid uncertainty");
				Assert::AreEqual(2, OpenLoopDisplayRate::LateRefreshes(v + 1.1 * P, v, P));
				Assert::AreEqual(3, OpenLoopDisplayRate::LateRefreshes(v + 2.5 * P, v, P));
			}
			Assert::AreEqual(0, OpenLoopDisplayRate::LateRefreshes(5.0, 1.0, 0.0), L"no period");
			Assert::AreEqual(0, OpenLoopDisplayRate::LateRefreshes(5.0, 0.0, 0.01), L"no plan");
		}

		// Schedule::NoteLate (open loop) acts as an observed late present.
		TEST_METHOD(NoteLateMovesTheChainAndDropsOne)
		{
			const double Pd = 1.0 / 60.0;
			Schedule schedule;
			schedule.Commit(1.0, { { 1u, 0.95 }, { 2u, 0.95 + Pd } });
			Assert::IsFalse(schedule.NoteLate(0, Pd));
			Assert::AreEqual(1.0, schedule.NextVsync());
			Assert::AreEqual(0, schedule.TakeLateDrops(), L"on time: nothing");
			// The first after the anchor re-anchors only (bug hunt 05 M2): the chain moves,
			// nothing is dropped, not late.
			Assert::IsFalse(schedule.NoteLate(1, Pd));
			Assert::AreEqual(1.0 + Pd, schedule.NextVsync(), 1e-12);
			Assert::AreEqual(0, schedule.TakeLateDrops());
			Assert::AreEqual(1ull, schedule.Reanchors());
			Assert::IsTrue(schedule.NoteLate(2, Pd));
			Assert::AreEqual(1.0 + 3 * Pd, schedule.NextVsync(), 1e-12);
			Assert::AreEqual(1, schedule.TakeLateDrops());
			Assert::AreEqual(0, schedule.TakeLateDrops(), L"consumed");
			// The pending plans moved too: present 1 at its moved vsync is on time.
			Assert::IsFalse(schedule.Observe(1u, 0.95 + 3 * Pd, Pd));
		}

		TEST_METHOD(ChangeWorthALine)
		{
			OpenLoopDisplayRate::Choice a, b;
			a.hz = 60.0;
			a.source = OpenLoopDisplayRate::Source::Dwm;
			b = a;
			b.hz = 60.03;
			Assert::IsFalse(OpenLoopDisplayRate::Changed(a, b), L"under 0.1%");
			b.hz = 60.1;
			Assert::IsTrue(OpenLoopDisplayRate::Changed(a, b));
			b = a;
			b.source = OpenLoopDisplayRate::Source::Host;
			Assert::IsTrue(OpenLoopDisplayRate::Changed(a, b), L"a new source");
			Assert::IsTrue(OpenLoopDisplayRate::Changed(OpenLoopDisplayRate::Choice(), a), L"the first rate");
		}
	};

	// Bug hunt 05 (render-ahead gate, queue credit, chain depth, re-anchoring).
	TEST_CLASS(RenderAheadGateFixTests)
	{
	public:
		static GateInput Heavy()
		{
			GateInput g;
			g.sourcePeriod = 1.0 / 24.0;
			g.displayPeriod = 1.0 / 60.0;
			g.costs.newFrameMs = 27.0;
			g.costs.extraMs = 7.0;
			g.costs.estimateMs = 2.0;
			return g;
		}

		// H3: a new generation, a new cadence or render_ahead switched on is a new epoch,
		// and a reset gate starts at full, free to step down again at once.
		TEST_METHOD(EpochChangesResetTheGate)
		{
			GateEpoch epoch;
			Assert::IsTrue(epoch.Changed(1, 2.5), L"the first frame");
			Assert::IsFalse(epoch.Changed(1, 2.5));
			Assert::IsFalse(epoch.Changed(1, 2.51), L"jitter in the measured rates");
			Assert::IsTrue(epoch.Changed(2, 2.51), L"a new generation");
			Assert::IsFalse(epoch.Changed(2, 2.51));
			Assert::IsTrue(epoch.Changed(2, 1.0), L"a new cadence (60p)");
			Assert::IsTrue(epoch.Changed(2, 2.5), L"and back");
			epoch.Invalidate();
			Assert::IsTrue(epoch.Changed(2, 2.5), L"render_ahead switched on");
			Assert::IsFalse(epoch.Changed(2, 2.5));
			// Small steps never add up to a missed change: the epoch keeps its own ratio.
			GateEpoch slow;
			slow.Changed(1, 2.5);
			bool changed = false;
			for (int i = 1; i <= 10; ++i)
				changed = slow.Changed(1, 2.5 + 0.005 * i) || changed;
			Assert::IsTrue(changed, L"0.05 in 0.005 steps");

			Gate gate;
			gate.Reset();
			GateInput light = Heavy();
			light.costs.newFrameMs = 20.0;
			Assert::IsTrue(gate.Update(0.0, light, true).changed);
			Assert::AreNotEqual(0, gate.Level());
			gate.Reset();
			Assert::AreEqual(0, gate.Level());
			const GateChange again = gate.Update(0.1, light, true);
			Assert::IsTrue(again.changed, L"a reset gate steps down again from full");
		}

		// H3: a cost window that empties keeps its last p95 for 30 s, then is unknown.
		TEST_METHOD(KnownCostHoldsThenForgets)
		{
			KnownCost x(4);
			Assert::IsFalse(x.Known());
			for (int i = 0; i < 3; ++i)
				x.Add(i * 0.1, 7.0);
			x.Trim(0.3);
			Assert::IsFalse(x.Measured());
			Assert::AreEqual(0.0, x.Current(), L"three samples: not measured, nothing held");
			x.Add(0.4, 7.0);
			x.Trim(0.4);
			Assert::IsTrue(x.Measured());
			Assert::AreEqual(7.0, x.Current());
			x.Trim(6.0);   // the window empties (5 s)
			Assert::IsFalse(x.Measured());
			Assert::IsTrue(x.Known());
			Assert::AreEqual(7.0, x.Current(), L"held");
			x.Trim(0.4 + KnownCost::kHoldSeconds + 0.1);
			Assert::IsFalse(x.Known(), L"30 s old: unknown again");
			Assert::AreEqual(0.0, x.Current());
			x.Add(40.0, 5.0);
			x.Reset();
			Assert::AreEqual<size_t>(0, x.Count());
			Assert::IsFalse(x.Known());
		}

		// M4: floor(lead / P_s), latched while the cadence holds; a single break keeps it.
		TEST_METHOD(QueueCreditLatches)
		{
			Assert::AreEqual<size_t>(0, CreditFrames(2.0 / 60.0, 1.0 / 24.0), L"33 ms of 41.7 ms: no whole frame");
			Assert::AreEqual<size_t>(1, CreditFrames(1.0 / 24.0, 1.0 / 24.0));
			Assert::AreEqual<size_t>(2, CreditFrames(2.5 / 30.0, 1.0 / 30.0));
			Assert::AreEqual<size_t>(0, CreditFrames(0.05, 0.0));

			const double Ps = 1.0 / 30.0, lead = 2.2 * Ps;
			CreditLatch latch;
			Assert::AreEqual<size_t>(2, latch.Commit(lead, Ps, 3.0));
			Assert::AreEqual<size_t>(2, latch.Break(10.0), L"a single break keeps the credit");
			Assert::AreEqual<size_t>(2, latch.Commit(lead, Ps, 3.0));
			Assert::AreEqual<size_t>(2, latch.Break(11.0));
			Assert::AreEqual<size_t>(2, latch.Break(11.0 + CreditLatch::kReleaseSeconds - 0.01));
			Assert::AreEqual<size_t>(0, latch.Break(11.0 + CreditLatch::kReleaseSeconds), L"broken for 2 s: returned");
			Assert::AreEqual<size_t>(0, latch.Frames());
			Assert::AreEqual<size_t>(2, latch.Commit(lead, Ps, 3.0));
			Assert::AreEqual<size_t>(2, latch.Commit(lead * 0.9, Ps, 3.01), L"the same cadence: latched");
			Assert::AreEqual<size_t>(1, latch.Commit(1.5 * Ps, Ps, 2.0), L"a new cadence: its own credit");
			latch.Reset();
			Assert::AreEqual<size_t>(0, latch.Frames());
			Assert::AreEqual<size_t>(0, latch.Break(20.0));
		}

		// M6: low latency and content without extras keep today's chain.
		TEST_METHOD(ChainDepthKeepsTodayWithoutExtras)
		{
			const ChainDepth today;
			Assert::AreEqual(3, today.buffers);
			Assert::AreEqual(2u, today.latency);
			Assert::IsTrue(ChainDepthFor(false, false, 2.5) == today, L"render_ahead off");
			Assert::IsTrue(ChainDepthFor(true, true, 2.5) == today, L"low latency");
			Assert::IsTrue(ChainDepthFor(true, false, 0.0) == today, L"cadence not known");
			Assert::IsTrue(ChainDepthFor(true, false, 1.0) == today, L"60p on 60 Hz: no extras");
			Assert::IsTrue(ChainDepthFor(true, false, 1.001) == today, L"59.94 on 60: no extras");
			const ChainDepth film = ChainDepthFor(true, false, 2.5);
			Assert::AreEqual(SwapchainBuffers(2.5), film.buffers);
			Assert::AreEqual(kQueuedFrameLatency, film.latency);
			Assert::IsTrue(ChainDepthFor(true, false, 2.0) != film);
		}

		// M7: X per vector mode; each level priced with its own, the saving counted once.
		TEST_METHOD(ExtraCostPerVectorMode)
		{
			// Both measured: level 0 = own, L1 = external; no estimate.
			GateCosts c = ExtraCosts(7.0, 4.0, 2.5, true);
			Assert::AreEqual(7.0, c.extraMs);
			Assert::AreEqual(4.0, c.extraCheaperMs, L"measured at L1: the saving is in it already");
			// Only the L1 window measured (the ladder sits at L1): level 0 = X_ext + saving,
			// not the cheaper X (before: level 0 priced cheap, the ladder oscillated).
			c = ExtraCosts(0.0, 4.0, 2.5, true);
			Assert::AreEqual(6.5, c.extraMs);
			Assert::AreEqual(4.0, c.extraCheaperMs);
			// Only level 0 measured: L1 = X_own - saving.
			c = ExtraCosts(7.0, 0.0, 2.5, true);
			Assert::AreEqual(7.0, c.extraMs);
			Assert::AreEqual(4.5, c.extraCheaperMs);
			c = ExtraCosts(7.0, 0.0, -1.0, true);
			Assert::AreEqual(7.0, c.extraCheaperMs, L"a negative saving counts as none");
			// No L1 (one mode for every level): the dearer, no cheaper price.
			c = ExtraCosts(5.0, 6.0, 2.5, false);
			Assert::AreEqual(6.0, c.extraMs);
			Assert::AreEqual(0.0, c.extraCheaperMs);
			c = ExtraCosts(0.0, 0.0, 2.5, true);
			Assert::AreEqual(0.0, c.extraMs);
			Assert::AreEqual(0.0, c.extraCheaperMs);

			// The oscillation: at L1 with only external extras timed, the up-check prices
			// level 0 with X_own (6.5 ms here), which does not fit, so the ladder stays.
			GateInput g = Heavy();
			g.l1Available = true;
			g.costs.newFrameMs = 20.0;
			const GateCosts atL1 = ExtraCosts(0.0, 4.0, 2.5, true);
			g.costs.extraMs = atL1.extraMs;
			g.costs.extraCheaperMs = atL1.extraCheaperMs;
			Assert::IsTrue(Fits(g, 1, 0.85), L"L1 fits: 20 + 2 + 1.5 x 4 = 28");
			Assert::IsFalse(Fits(g, 0, 0.85 - Gate::kUpMargin), L"level 0 at 6.5 ms does not fit u - 0.10");
			GateInput old = g;
			old.costs.extraMs = 4.0;   // the old single window at L1
			Assert::IsTrue(Fits(old, 0, 0.85 - Gate::kUpMargin), L"before: level 0 priced with the L1 extra");
		}

		// L1: the cadence clamp is not a step down: no change, no lastDown (recovery is
		// not delayed by 10 s).
		TEST_METHOD(CadenceClampIsNotAStepDown)
		{
			GateInput overload = Heavy();
			overload.l1Available = true;
			overload.costs.newFrameMs = 60.0;
			Gate gate;
			gate.Reset();
			for (int t = 0; t <= 100; ++t)
				gate.Update(t / 10.0, overload, false);
			Assert::AreEqual(HoldLevel(2), gate.Level());
			// 30 s later the cadence changes to one extra: the level clamps to its hold.
			GateInput thirty = overload;
			thirty.displayPeriod = 1.0 / 30.0;
			const GateChange clamp = gate.Update(40.0, thirty, false);
			Assert::IsFalse(clamp.changed, L"no change logged");
			Assert::AreEqual(HoldLevel(1), gate.Level());
			Assert::AreEqual(std::string(""), std::string(clamp.why));
			// A light load at the new cadence steps up after 5 s under, not 10 s after the clamp.
			GateInput light = thirty;
			light.costs.newFrameMs = 20.0;
			light.costs.extraMs = 4.0;
			light.costs.estimateMs = 1.0;
			bool up = false;
			for (int t = 401; t <= 460 && !up; ++t)
				up = gate.Update(t / 10.0, light, false).changed;
			Assert::IsTrue(up, L"up 5 s after the clamp");
		}

		// M2: the first observation after a new anchor re-anchors only; later lateness is
		// late as before. A break re-arms it.
		TEST_METHOD(FirstObservationAfterRestartReanchors)
		{
			const double Pd = 1.0 / 60.0;
			Schedule schedule;
			bool restart = false, behind = false;
			const double v = schedule.FirstVsync(1.0, Pd, 0.995, restart, behind);
			Assert::IsTrue(restart);
			schedule.Commit(v + 3 * Pd, { { 1u, v }, { 2u, v + Pd }, { 3u, v + 2 * Pd } });
			// A's GPU work was still running: it shows two refreshes after the anchor.
			Assert::IsFalse(schedule.Observe(1u, v + 2 * Pd, Pd), L"re-anchor, not late");
			Assert::AreEqual(0, schedule.TakeLateDrops(), L"nothing dropped");
			Assert::AreEqual(v + 5 * Pd, schedule.NextVsync(), 1e-12, L"the chain moved");
			Assert::AreEqual(1ull, schedule.Reanchors());
			// The pending presents moved with it.
			Assert::IsFalse(schedule.Observe(2u, v + 3 * Pd, Pd));
			// Genuine lateness afterwards is late.
			Assert::IsTrue(schedule.Observe(3u, v + 6 * Pd, Pd));
			Assert::AreEqual(1, schedule.TakeLateDrops());
			// A chained commit does not re-arm; a break does.
			schedule.Commit(2.0, { { 4u, 1.9 } });
			Assert::IsTrue(schedule.Observe(4u, 1.9 + Pd, Pd), L"chained: late");
			schedule.TakeLateDrops();
			schedule.Break();
			schedule.Commit(3.0, { { 5u, 2.9 } });
			Assert::IsFalse(schedule.Observe(5u, 2.9 + Pd, Pd), L"after a break: re-anchor");
			Assert::AreEqual(2ull, schedule.Reanchors());
			// An on-time first observation also uses up the re-anchor.
			schedule.Break();
			schedule.Commit(4.0, { { 6u, 3.9 }, { 7u, 3.9 + Pd } });
			Assert::IsFalse(schedule.Observe(6u, 3.9, Pd));
			Assert::IsTrue(schedule.Observe(7u, 3.9 + 2 * Pd, Pd));
		}

		// On-screen 2026-10-17: an anchor taken in a start-up backlog (L 1.2 s) while the
		// real latency is 0.2 s is replaced after a second of film time; one short dip and
		// a healthy chain (phi0 from the restart's -lead/P_s upward) never replace it.
		TEST_METHOD(AnchorTooLateIsReplacedWhenSustained)
		{
			const double Ps = 1001.0 / 24000.0, Pd = 1.0 / 60.0;
			const double lead = PlannedLead(Ps, Pd);
			Schedule schedule;
			Assert::IsFalse(schedule.AnchorTooLate(1.0, 0.0, lead, Ps), L"not anchored");
			schedule.AnchorLatency(true, 1.2, 0.0);   // the backlog anchor
			// One frame that comes early, then a frame on the anchor: no replacement.
			Assert::IsFalse(schedule.AnchorTooLate(10.0 * Ps + 0.2, 10.0 * Ps, lead, Ps));
			Assert::IsFalse(schedule.AnchorTooLate(11.0 * Ps + 1.2 + lead, 11.0 * Ps, lead, Ps));
			// Sustained: replaced once after a second, then the run starts again.
			int replaced = 0, at = -1;
			for (int i = 20; i < 20 + 48; ++i)
				if (schedule.AnchorTooLate(i * Ps + 0.2, i * Ps, lead, Ps))
				{
					++replaced;
					if (at < 0) at = i;
					schedule.AnchorLatency(true, i * Ps + 0.2, i * Ps);
				}
			Assert::AreEqual(1, replaced, L"replaced once");
			Assert::IsTrue(at >= 20 + 23 && at <= 20 + 25, L"after a second of film time");
			Assert::AreEqual(1ull, schedule.AnchorsLowered());
			// A healthy chain: the restart's phi0 is -lead/P_s, chained phases up to 1.
			Schedule healthy;
			healthy.AnchorLatency(true, 0.15, 0.0);
			for (int i = 1; i < 2000; ++i)
			{
				const double phi0 = -lead / Ps + std::fmod(i * 0.37, 1.0 + lead / Ps);
				Assert::IsFalse(healthy.AnchorTooLate(i * Ps + 0.15 + lead + phi0 * Ps, i * Ps, lead, Ps));
			}
			// Within the margin (less than a source period below the restart's phase).
			for (int i = 1; i < 100; ++i)
				Assert::IsFalse(healthy.AnchorTooLate(i * Ps + 0.15 - 0.9 * Ps, i * Ps, lead, Ps));
		}

		// M5: open-loop drift corrections reach the gate only when sustained (2 in 2 s).
		TEST_METHOD(DriftCorrectionsOnlyWhenSustained)
		{
			SustainedLateness drift;
			Assert::IsFalse(drift.Note(0.0), L"one correction: not the gate's");
			Assert::IsFalse(drift.Note(2.5), L"2.5 s later: not sustained");
			Assert::IsTrue(drift.Note(3.5), L"two in 2 s");
			Assert::IsFalse(drift.Note(3.6), L"the count starts again");
			Assert::IsTrue(drift.Note(4.0));
			drift.Reset();
			Assert::IsFalse(drift.Note(4.1));

			// A slow drift (one correction every ~170 s, 100 ppm at 60 Hz) never moves the
			// ladder; the gate with a light load stays at full.
			Gate gate;
			gate.Reset();
			GateInput light = Heavy();
			light.costs.newFrameMs = 20.0;
			light.costs.extraMs = 4.0;
			SustainedLateness slow;
			for (int i = 0; i < 20; ++i)
			{
				const double now = i * 170.0;
				gate.Update(now, light, slow.Note(now));
				Assert::AreEqual(0, gate.Level());
			}
			// Sustained lateness (every frame late) still steps down.
			SustainedLateness fast;
			bool stepped = false;
			for (int i = 0; i < 4 && !stepped; ++i)
			{
				const double now = 4000.0 + i / 24.0;
				stepped = gate.Update(now, light, fast.Note(now)).changed;
			}
			Assert::IsTrue(stepped);
		}
	};

	// M2 P6-4: Presenter API behavioral contracts (P7-15: retired copied-code PresenterLegacy oracle).
	TEST_CLASS(PresenterApiTests)
	{
	public:
		TEST_METHOD(DefaultsMatchTheRendererMembers)
		{
			Presenter p;
			Assert::AreEqual(0, p.gate.Level());
			Assert::AreEqual(1, p.mainInterval);
			Assert::AreEqual(1, p.lastMainInterval);
			Assert::AreEqual(0.0, p.targetLeadMs);
			Assert::AreEqual(0.0, p.estimatedLeadMs.load());
			Assert::AreEqual<size_t>(0, p.creditFrames.load());
			Assert::IsFalse(p.committed);
			Assert::IsFalse(p.l1);
			Assert::AreEqual(0ull, p.gateResets);
			Assert::AreEqual(0ull, p.intervalPresents);
			Assert::IsTrue(p.chainDepth == ChainDepth());
			Assert::IsFalse(p.schedule.Active());
		}

		TEST_METHOD(BreakKeepsTheLatchedCreditThenReturnsIt)
		{
			Presenter p;
			p.creditFrames.store(p.credit.CommitFrames(1, 2.5));
			p.mainInterval = 3;
			p.targetLeadMs = 12.0;
			p.estimatedLeadMs.store(9.0);
			const size_t latched = p.creditFrames.load();
			Assert::IsTrue(latched > 0, L"one frame latched");

			const double t0 = 10.0;
			const double beforeRelease[] = { t0, t0 + 0.5, t0 + CreditLatch::kReleaseSeconds - 0.1 };
			for (double now : beforeRelease)
			{
				p.Break(now);
				Assert::AreEqual(latched, p.creditFrames.load(), L"credit stays latched while broken < kReleaseSeconds");
				Assert::AreEqual(1, p.mainInterval);
				Assert::AreEqual(0.0, p.targetLeadMs);
				Assert::AreEqual(0.0, p.estimatedLeadMs.load());
				Assert::IsFalse(p.schedule.Active());
			}
			// Exactly at and past CreditLatch::kReleaseSeconds: latched credit is returned to 0.
			p.Break(t0 + CreditLatch::kReleaseSeconds);
			Assert::AreEqual<size_t>(0, p.creditFrames.load(), L"returned after CreditLatch::kReleaseSeconds broken");
			p.Break(t0 + CreditLatch::kReleaseSeconds + 0.1);
			Assert::AreEqual<size_t>(0, p.creditFrames.load());
		}

		TEST_METHOD(ResetGateStartsTheEpochAgain)
		{
			Presenter p;
			for (int i = 0; i < 20; ++i)
			{
				p.newFrameCost.Add(i * 0.01, 30.0);
				p.extraCostOwn.Add(i * 0.01, 9.0);
				p.extraCostExternal.Add(i * 0.01, 8.0);
				p.estimateCost.Add(i * 0.01, 2.0);
			}
			p.creditFrames.store(p.credit.CommitFrames(1, 2.5));
			p.l1 = true;
			// Over budget: a late frame steps the ladder down at once.
			PresenterGateFrame f;
			f.sourcePeriod = 1.0 / 24.0;
			f.displayPeriod = 1.0 / 60.0;
			f.late = true;
			f.maxExtras = 2;
			p.UpdateGate(1.0, f);
			const int before = p.gate.Level();
			Assert::IsTrue(before > 0);
			Assert::AreEqual(before, p.ResetGate());
			Assert::AreEqual(0, p.gate.Level());
			Assert::AreEqual<size_t>(0, p.newFrameCost.Count());
			Assert::IsFalse(p.extraCostOwn.Known());
			Assert::IsFalse(p.extraCostExternal.Known());
			Assert::IsFalse(p.estimateCost.Known());
			Assert::AreEqual<size_t>(0, p.credit.Frames());
			Assert::AreEqual<size_t>(0, p.creditFrames.load());
			Assert::IsFalse(p.l1);
			Assert::AreEqual(1ull, p.gateResets);
			Assert::AreEqual(0, p.ResetGate());
			Assert::AreEqual(2ull, p.gateResets);
		}

		TEST_METHOD(TakeMainIntervalClampsAndCounts)
		{
			Presenter p;
			const int pending[] = { -3, 0, 1, 2, 3, 4, 5, 9, 1, 2 };
			unsigned long long expectedMulti = 0;
			for (int value : pending)
			{
				const int expected = std::max(1, std::min(value, kMaxSyncInterval));
				if (expected > 1)
					++expectedMulti;
				Assert::AreEqual(expected, p.TakeMainInterval(value));
				Assert::AreEqual(expected, p.lastMainInterval);
				Assert::AreEqual(expectedMulti, p.intervalPresents);
			}
			Assert::AreEqual(6ull, p.intervalPresents);
			Assert::AreEqual(kMaxSyncInterval, p.TakeMainInterval(100));
		}

		// Direct behavioral specification for Presenter::UpdateGate:
		// unmeasured gating, immediate late-frame degradation, sustained over-budget degradation,
		// L1 activation & negative control (l1Available == false), probing flag, queueDepth source,
		// and sustained under-budget recovery.
		TEST_METHOD(UpdateGateEnforcesDegradationAndRecoverySpec)
		{
			Presenter p;
			p.chainDepth = ChainDepthFor(true, false, 2.5);
			const double sourcePeriod = 1.0 / 24.0;
			const double displayPeriod = 1.0 / 60.0;
			const int maxExtras = MaxExtras(sourcePeriod / displayPeriod);
			double now = 0.0;

			// 1. Unmeasured, non-late frames must NOT evaluate the gate or degrade.
			PresenterGateFrame f;
			f.sourcePeriod = sourcePeriod;
			f.displayPeriod = displayPeriod;
			f.utilisation = 0.80;
			f.vpOwnedChain = true;
			f.l1Available = true;
			f.maxExtras = maxExtras;
			f.late = false;
			for (int i = 0; i < 5; ++i)
			{
				now += sourcePeriod;
				p.newFrameCost.Add(now, 8.0);
				const PresenterGateResult r = p.UpdateGate(now, f);
				Assert::IsFalse(r.evaluated, L"unmeasured non-late frames must not evaluate the gate");
				Assert::AreEqual(0, r.level);
				Assert::AreEqual(static_cast<int>(p.chainDepth.latency), r.input.queueDepth);
			}
			// Negative control: non-VP-owned swapchain falls back to queueDepth == 2.
			f.vpOwnedChain = false;
			const PresenterGateResult nonOwned = p.UpdateGate(now, f);
			Assert::AreEqual(2, nonOwned.input.queueDepth, L"non-VP-owned chain must report queueDepth == 2");
			f.vpOwnedChain = true;

			// 2. A late frame evaluates immediately even when unmeasured and degrades level > 0.
			now += sourcePeriod;
			f.late = true;
			const PresenterGateResult lateRes = p.UpdateGate(now, f);
			Assert::IsTrue(lateRes.evaluated, L"late frame must evaluate immediately");
			Assert::IsTrue(lateRes.change.changed && lateRes.level >= 1, L"late frame must degrade level");
			Assert::IsFalse(lateRes.probing, L"probing reflects pre-update degraded state (was level 0)");
			Assert::AreEqual(lateRes.level < HoldLevel(maxExtras), p.l1,
				L"L1 activates when l1Available && 1 <= level < HoldLevel(maxExtras)");

			// Next frame while degraded with no known extra cost must flag probing;
			// negative control: when l1Available == false, p.l1 must stay false even while degraded.
			now += sourcePeriod;
			f.late = false;
			f.l1Available = false;
			const PresenterGateResult degradedRes = p.UpdateGate(now, f);
			Assert::IsTrue(degradedRes.probing, L"degraded with no known extra cost must flag probing");
			Assert::IsFalse(p.l1, L"L1 must never activate when l1Available is false");

			// 3. ResetGate restores level 0, then sustained over-budget measurements degrade the ladder.
			Assert::IsTrue(p.ResetGate() >= 1);
			Assert::AreEqual(0, p.gate.Level());
			f.l1Available = true;
			f.ditherMsOwn = 1.5;
			f.ditherMsExternal = 0.5;
			int peakLevel = 0;
			for (int i = 0; i < 400; ++i)
			{
				now += sourcePeriod;
				p.newFrameCost.Add(now, 32.0);
				p.extraCostOwn.Add(now, 14.0);
				p.estimateCost.Add(now, 2.0);
				const PresenterGateResult r = p.UpdateGate(now, f);
				if (r.level > peakLevel)
					peakLevel = r.level;
			}
			Assert::IsTrue(peakLevel >= 1, L"sustained over-budget cost must degrade the gate");

			// 4. Sustained well-under-budget measurements recover back to level 0.
			int finalLevel = peakLevel;
			for (int i = 0; i < 800; ++i)
			{
				now += sourcePeriod;
				p.newFrameCost.Add(now, 4.0);
				p.extraCostOwn.Add(now, 1.5);
				p.extraCostExternal.Add(now, 1.0);
				p.estimateCost.Add(now, 0.5);
				finalLevel = p.UpdateGate(now, f).level;
			}
			Assert::IsTrue(finalLevel < peakLevel, L"sustained headroom must recover the gate from peak degradation");
		}
	};

	// M2 P6 rest: Presenter budget, commit, restart and bookkeeping contracts
	// (P7-15: retired copied-code PresenterRestLegacy oracle; retained only FakeTimer double).
	namespace PresenterTestDoubles
	{
		// A stand-in for AlphaD3D11FrameGpuTimer: its Sample / ResolveResult shape.
		struct FakeTimer
		{
			struct Sample
			{
				uint64_t submissionSerial = 0;
				double milliseconds = 0.0;
			};
			enum class ResolveResult
			{
				Empty,
				NotReady,
				Discarded,
				Resolved,
			};
			std::deque<std::pair<ResolveResult, Sample>> results;
			int calls = 0;
			ResolveResult TryResolveOldest(int* context, Sample& sample)
			{
				++calls;
				if (!context || results.empty())
					return ResolveResult::Empty;
				const std::pair<ResolveResult, Sample> r = results.front();
				results.pop_front();
				sample = r.second;
				return r.first;
			}
		};
	}

	TEST_CLASS(PresenterRestApiTests)
	{
	public:
		TEST_METHOD(MovedMembersKeepTheRendererDefaults)
		{
			Presenter p;
			Assert::IsFalse(p.budgetVeto);
			Assert::AreEqual<size_t>(0, p.budgetCredit);
			Assert::IsTrue(p.extraTimerModes.empty());
			Assert::IsTrue(p.extraIds.empty());
			Assert::IsTrue(p.mainRefresh.empty());
			Assert::IsTrue(p.idsSwapchain == nullptr);
			Assert::AreEqual(0.0, p.displayRate.hz);
			Assert::IsTrue(p.displayRate.source == OpenLoopDisplayRate::Source::None);
			Assert::IsFalse(p.displayRate.openLoop);
			Assert::AreEqual(0u, p.expectedPresent);
			Assert::AreEqual(0.0, p.lead);
			Assert::AreEqual(0ull, p.frames + p.restarts + p.late + p.dropped + p.held);
			Assert::IsTrue(p.presentIntervals.empty());
			Assert::AreEqual(0ull, p.observedSeen);
			Assert::AreEqual(0.0, p.shownError[0] + p.shownError[1]);
			Assert::AreEqual(0ull, p.shownCount[0] + p.shownCount[1] + p.shownOnTime[0] + p.shownOnTime[1]);
			Assert::AreEqual(0ull, p.openLoopFrames + p.lateByPresent + p.flushReanchors);
			Assert::IsFalse(p.openLoopLate);
			Assert::IsTrue(p.Active(true));
			Assert::IsFalse(p.Active(false));
			const double a = Presenter::Now();
			const double b = Presenter::Now();
			Assert::IsTrue(a > 0.0 && b >= a, L"the steady clock");
		}

		// Direct behavioral specification for UpdateBudget + ApplyBudgetVeto + ClearBudget:
		// veto engagement breaks the schedule and returns latched credit immediately;
		// veto release invalidates the gate epoch so the ladder re-anchors; repeated unchanged
		// decisions report changed == false (negative control).
		TEST_METHOD(BudgetVetoReleasesCreditAndClearInvalidatesEpoch)
		{
			Presenter p;
			// Establish an active schedule with latched queue credit and a recorded epoch.
			BudgetDecision fits;
			fits.fits = true;
			fits.creditFrames = 2;
			const PresenterBudgetChange initial = p.UpdateBudget(fits);
			Assert::IsFalse(initial.changed, L"initial fits matches default non-veto state");
			Assert::IsFalse(p.budgetVeto);
			Assert::AreEqual<size_t>(2, p.budgetCredit);
			Assert::IsTrue(p.Active(true));
			Assert::IsTrue(p.epoch.Changed(7, 2.5));
			Assert::IsFalse(p.epoch.Changed(7, 2.5), L"same epoch is now latched");

			PresenterCommit commit;
			commit.nextFirstVsync = 1.0;
			commit.nextInterval = 3;
			commit.storeCredit = true;
			commit.queueCredit = true;
			commit.cadenceRatio = 2.5;
			p.Commit(commit, { { 11u, 0.99 } });
			Assert::IsTrue(p.schedule.Active());
			Assert::IsTrue(p.creditFrames.load() > 0, L"extras commit must latch credit");

			// Negative control: repeating fits=true reports no veto change and preserves schedule & credit.
			const PresenterBudgetChange repeatFits = p.UpdateBudget(fits);
			Assert::IsFalse(repeatFits.changed);
			Assert::IsTrue(p.schedule.Active());
			Assert::IsTrue(p.creditFrames.load() > 0);

			// Engage veto (fits = false): clears credit immediately, breaks schedule, disables Active(true).
			BudgetDecision over;
			over.fits = false;
			over.creditFrames = 3;
			const PresenterBudgetChange toVeto = p.UpdateBudget(over);
			Assert::IsTrue(toVeto.changed && toVeto.veto);
			Assert::AreEqual<size_t>(0, p.budgetCredit, L"veto zeroes budgetCredit regardless of input creditFrames");
			p.ApplyBudgetVeto(toVeto.veto, 10.0);
			Assert::IsTrue(p.budgetVeto);
			Assert::IsFalse(p.Active(true), L"Active(true) must be false under budget veto");
			Assert::IsFalse(p.schedule.Active(), L"veto must break active schedule");
			Assert::AreEqual(1, p.mainInterval);
			Assert::AreEqual<size_t>(0, p.credit.Frames());
			Assert::AreEqual<size_t>(0, p.creditFrames.load());

			// Negative control: repeating fits=false does not report another transition.
			Assert::IsFalse(p.UpdateBudget(over).changed);

			// Release veto (fits = true): restores Active(true) and invalidates epoch.
			const PresenterBudgetChange release = p.UpdateBudget(fits);
			Assert::IsTrue(release.changed && !release.veto);
			p.ApplyBudgetVeto(release.veto, 11.0);
			Assert::IsFalse(p.budgetVeto);
			Assert::IsTrue(p.Active(true));
			Assert::IsTrue(p.epoch.Changed(7, 2.5), L"releasing veto must invalidate the gate epoch");

			// ClearBudget clears both veto and credit unconditionally.
			p.budgetVeto = true;
			p.budgetCredit = 2;
			p.ClearBudget();
			Assert::IsFalse(p.budgetVeto);
			Assert::AreEqual<size_t>(0, p.budgetCredit);
		}

		// Direct behavioral specification for Presenter::Commit & PublishEstimatedLead:
		// hold-only vs extras commit, queue credit latching, open-loop lateness re-anchor on new chain
		// vs late flag on running chain, and PublishEstimatedLead gating.
		TEST_METHOD(CommitEnforcesScheduleCreditAndOpenLoopLatenessInvariants)
		{
			Presenter p;
			p.budgetCredit = 2;

			// 1. Hold-only commit (storeCredit == false): activates schedule, leaves credit untouched.
			p.BeginFrame();
			Assert::IsFalse(p.committed);
			PresenterCommit hold;
			hold.nextFirstVsync = 2.0;
			hold.nextInterval = 3;
			hold.expectedPresent = 12;
			hold.storeCredit = false;
			p.Commit(hold, { { 10u, 1.98 }, { 11u, 1.99 } });
			Assert::IsTrue(p.committed);
			Assert::IsTrue(p.schedule.Active());
			Assert::AreEqual(3, p.mainInterval);
			Assert::AreEqual(12u, p.expectedPresent);
			Assert::AreEqual<size_t>(0, p.creditFrames.load(), L"hold-only commit must not latch queue credit");

			// 2. Extras commit with queueCredit == true latches credit; queueCredit == false stores 0.
			p.BeginFrame();
			PresenterCommit extras;
			extras.nextFirstVsync = 2.0 + 1.0 / 24.0;
			extras.nextInterval = 2;
			extras.expectedPresent = 15;
			extras.storeCredit = true;
			extras.queueCredit = true;
			extras.cadenceRatio = 2.5;
			p.Commit(extras, { { 13u, 2.01 }, { 14u, 2.02 } });
			Assert::IsTrue(p.creditFrames.load() > 0 && p.creditFrames.load() <= p.budgetCredit);

			p.BeginFrame();
			extras.queueCredit = false;
			p.Commit(extras, { { 16u, 2.05 } });
			Assert::AreEqual<size_t>(0, p.creditFrames.load(), L"queueCredit == false must clear stored credit");

			// 3. Open-loop lateness immediately after RestartChain re-anchors instead of dropping.
			p.RestartChain();
			Assert::IsFalse(p.schedule.Active());
			const unsigned long long reanchorsBefore = p.schedule.Reanchors();
			p.BeginFrame();
			PresenterCommit lateAfterRestart;
			lateAfterRestart.nextFirstVsync = 3.0;
			lateAfterRestart.nextInterval = 2;
			lateAfterRestart.lateRefreshes = 2;
			lateAfterRestart.displayPeriod = 1.0 / 60.0;
			lateAfterRestart.storeCredit = true;
			lateAfterRestart.queueCredit = true;
			lateAfterRestart.cadenceRatio = 2.5;
			p.Commit(lateAfterRestart, { { 20u, 2.98 }, { 21u, 2.99 } });
			Assert::IsTrue(p.schedule.Reanchors() > reanchorsBefore,
				L"open-loop lateness on a freshly anchored chain must re-anchor");

			// 4. PublishEstimatedLead publishes targetLeadMs iff committed && !known && openLoop.
			p.targetLeadMs = 14.5;
			p.displayRate.openLoop = true;
			p.PublishEstimatedLead(false);
			Assert::AreEqual(14.5, p.estimatedLeadMs.load(), 1e-9, L"open-loop unknown timing publishes targetLeadMs");
			// Negative controls: timing known, closed-loop, or uncommitted must publish 0.0.
			p.PublishEstimatedLead(true);
			Assert::AreEqual(0.0, p.estimatedLeadMs.load(), 1e-9, L"known timing must zero estimatedLeadMs");
			p.displayRate.openLoop = false;
			p.PublishEstimatedLead(false);
			Assert::AreEqual(0.0, p.estimatedLeadMs.load(), 1e-9, L"closed-loop must zero estimatedLeadMs");
			p.displayRate.openLoop = true;
			p.BeginFrame(); // committed = false
			p.PublishEstimatedLead(false);
			Assert::AreEqual(0.0, p.estimatedLeadMs.load(), 1e-9, L"uncommitted frame must zero estimatedLeadMs");
		}

		// RestartChain is the schedule's break only, unlike Break(now).
		TEST_METHOD(RestartChainKeepsTheCommitState)
		{
			Presenter p;
			p.budgetCredit = 1;
			PresenterCommit c;
			c.nextInterval = 3;
			c.storeCredit = true;
			c.queueCredit = true;
			c.cadenceRatio = 2.5;
			std::vector<std::pair<uint32_t, double>> planned{ { 5u, 1.0 } };
			p.Commit(c, planned);
			p.targetLeadMs = 12.0;
			p.estimatedLeadMs.store(9.0);
			Assert::IsTrue(p.schedule.Active());
			Assert::AreEqual<size_t>(1, p.creditFrames.load());
			p.RestartChain();
			Assert::IsFalse(p.schedule.Active());
			Assert::AreEqual<size_t>(0, p.schedule.Pending());
			Assert::AreEqual(3, p.mainInterval);
			Assert::AreEqual(12.0, p.targetLeadMs);
			Assert::AreEqual(9.0, p.estimatedLeadMs.load());
			Assert::AreEqual<size_t>(1, p.creditFrames.load());
			Assert::IsTrue(p.committed);
			p.Break(100.0);
			Assert::AreEqual(1, p.mainInterval, L"Break(now) is the other one");
		}

		// The GPU timers: X by its serial's vector mode, E into its own window, at most 8
		// per timer, a pending one stops that timer.
		TEST_METHOD(ResolveTimersFeedsTheCostWindows)
		{
			using PresenterTestDoubles::FakeTimer;
			Presenter p;
			for (unsigned long long serial = 1; serial <= 12; ++serial)
			{
				const bool external = serial % 3 == 0;
				p.NoteExtraTimerMode(serial, external);
			}
			FakeTimer extra, estimate;
			for (unsigned long long serial = 1; serial <= 10; ++serial)
			{
				FakeTimer::Sample sample;
				sample.submissionSerial = serial;
				sample.milliseconds = static_cast<double>(serial);
				extra.results.emplace_back(serial == 4 ? FakeTimer::ResolveResult::Discarded :
					FakeTimer::ResolveResult::Resolved, sample);
			}
			FakeTimer::Sample e;
			e.milliseconds = 2.0;
			estimate.results.emplace_back(FakeTimer::ResolveResult::Resolved, e);
			estimate.results.emplace_back(FakeTimer::ResolveResult::NotReady, e);
			estimate.results.emplace_back(FakeTimer::ResolveResult::Resolved, e);
			// Serials 1..8 resolved (cap 8 per call), serial 4 discarded -> 7 samples:
			// external (multiples of 3): {3, 6} -> 2; own: {1, 2, 5, 7, 8} -> 5; remaining modes {9..12} -> 4.
			int context = 0;
			p.ResolveTimers(extra, estimate, &context, 5.0, false);
			Assert::AreEqual(8, extra.calls, L"at most 8 per timer");
			Assert::AreEqual(2, estimate.calls, L"a pending timer stops");
			Assert::AreEqual<size_t>(5, p.extraCostOwn.Count());
			Assert::AreEqual<size_t>(2, p.extraCostExternal.Count());
			Assert::AreEqual<size_t>(1, p.estimateCost.Count());
			Assert::AreEqual<size_t>(4, p.extraTimerModes.size(), L"serials 9..12 remain unconsumed");
			// An unknown serial takes the last extra's mode; the 64 newest are kept.
			Assert::IsTrue(p.TakeExtraTimerMode(1000, true));
			Assert::IsTrue(p.extraTimerModes.empty());
			for (unsigned long long serial = 0; serial < 100; ++serial)
				p.NoteExtraTimerMode(serial, false);
			Assert::AreEqual<size_t>(64, p.extraTimerModes.size());
			Assert::AreEqual(36ull, p.extraTimerModes.front().first);
		}

		// The bookkeeping the extension reads: one swapchain's ids, the renderer's caps,
		// a main refresh kept once and never for an extra, the shown-error diagnostics.
		TEST_METHOD(PresentBookkeepingKeepsTheRendererRules)
		{
			Presenter p;
			int chainA = 0, chainB = 0;
			p.NoteIdsSwapchain(&chainA);
			for (uint32_t id = 1; id <= 300; ++id)
				p.NoteExtraPresent(id);
			Assert::AreEqual<size_t>(256, p.extraIds.size());
			Assert::AreEqual(45u, p.extraIds.front());
			for (uint32_t id = 1000; id < 1100; ++id)
				p.NoteMainRefresh(id, id * 2);
			Assert::AreEqual<size_t>(64, p.mainRefresh.size());
			p.NoteIdsSwapchain(&chainA);
			Assert::AreEqual<size_t>(256, p.extraIds.size(), L"the same swapchain keeps its ids");
			p.NoteIdsSwapchain(&chainB);
			Assert::IsTrue(p.extraIds.empty() && p.mainRefresh.empty());
			Assert::IsTrue(p.idsSwapchain == &chainB);
			p.NoteExtraPresent(7);
			p.NoteStatisticsPresent(7, 70);
			Assert::IsTrue(p.mainRefresh.empty(), L"an extra is not a main present");
			p.NoteStatisticsPresent(8, 80);
			p.NoteStatisticsPresent(8, 81);
			Assert::AreEqual<size_t>(1, p.mainRefresh.size(), L"kept once");
			Assert::AreEqual(80u, p.mainRefresh.back().second);
			p.ClearPresentIds();
			Assert::IsTrue(p.extraIds.empty() && p.mainRefresh.empty() && p.idsSwapchain == nullptr);
			// Intervals: uncapped at the main present, 128 kept after an extra.
			for (uint32_t id = 1; id <= 200; ++id)
				p.NotePresentInterval(id, 1, 0);
			Assert::AreEqual<size_t>(200, p.presentIntervals.size());
			p.NotePresentInterval(201, 2, 128);
			Assert::AreEqual<size_t>(128, p.presentIntervals.size());
			// Observations: planned presents shown late (+0.7), early (-0.2), and on-time (+0.1),
			// partitioned by SyncInterval == 1 (kind 0) vs SyncInterval > 1 (kind 1), with idempotent NoteObservation().
			p.presentIntervals.clear();
			const double period = 1.0 / 60.0;
			std::vector<std::pair<uint32_t, double>> planned;
			for (uint32_t id = 1; id <= 40; ++id)
			{
				planned.emplace_back(id, id * period);
				p.NotePresentInterval(id, id % 4 == 0 ? 2 : 1, 128);
			}
			p.schedule.Commit(41 * period, planned);
			double expectedError[2] = { 0.0, 0.0 };
			unsigned long long expectedCount[2] = { 0, 0 };
			unsigned long long expectedOnTime[2] = { 0, 0 };
			int shiftRefreshes = 0;
			for (uint32_t id = 1; id <= 40; ++id)
			{
				const double errRefreshes = id % 5 == 0 ? 0.7 : id % 3 == 0 ? -0.2 : 0.1;
				const double shown = id * period + errRefreshes * period;
				p.schedule.Observe(id, shown, period);
				const unsigned long long obsBefore = p.observedSeen;
				p.NoteObservation();
				p.NoteObservation();   // idempotence negative control: no second count
				if (p.observedSeen != obsBefore)
				{
					// Schedule::Observe measures error against the shifted planned vsync and shifts remaining
					// pending entries by round(observedErr) whenever |observedErr| > 0.5 refreshes.
					const double observedErr = errRefreshes - static_cast<double>(shiftRefreshes);
					if (observedErr > 0.5)
						shiftRefreshes += static_cast<int>(std::round(observedErr));
					else if (observedErr < -0.5)
						shiftRefreshes -= static_cast<int>(std::round(-observedErr));
					const int kindIndex = (id % 4 == 0) ? 1 : 0;
					expectedError[kindIndex] += observedErr;
					++expectedCount[kindIndex];
					if (std::abs(observedErr) <= 0.5)
						++expectedOnTime[kindIndex];
				}
				for (int kindIndex = 0; kindIndex < 2; ++kindIndex)
				{
					Assert::AreEqual(expectedError[kindIndex], p.shownError[kindIndex], 1e-9);
					Assert::AreEqual(expectedCount[kindIndex], p.shownCount[kindIndex]);
					Assert::AreEqual(expectedOnTime[kindIndex], p.shownOnTime[kindIndex]);
				}
			}
			Assert::AreEqual(30ull, p.shownCount[0], L"30 SyncInterval==1 presents");
			Assert::AreEqual(10ull, p.shownCount[1], L"10 SyncInterval==2 presents");
			Assert::AreEqual(40ull, p.observedSeen);
		}
	};
	// P6 rest S1 (TD-readiness audit 93 (a)2): the analysis floor is an input of the delay
	// budget and the floor-vs-credit policy is selectable; with no floor above
	// kBudgetMinQueued the decision is today's in both policies.
	TEST_CLASS(PresenterFloorTests)
	{
	public:
		TEST_METHOD(AnalysisFloorTakesTheDeclaredLeadPlusTwo)
		{
			Assert::AreEqual(size_t{ 0 }, VpQueueRules::AnalysisFloorFrames(0, 0));
			Assert::AreEqual(size_t{ 3 }, VpQueueRules::AnalysisFloorFrames(3, 0), L"no declared lead: the motion floor");
			Assert::AreEqual(size_t{ 4 }, VpQueueRules::AnalysisFloorFrames(3, 2), L"lead 2 + 2 above the motion floor");
			Assert::AreEqual(size_t{ 5 }, VpQueueRules::AnalysisFloorFrames(5, 2), L"the motion floor above lead + 2");
			Assert::AreEqual(size_t{ 3 }, VpQueueRules::AnalysisFloorFrames(0, 1));
		}

		TEST_METHOD(NoFloorAboveTheMinimumKeepsTodaysDecision)
		{
			const double sources[] = { 23.976, 24.0, 25.0, 29.97, 30.0, 50.0, 59.94, 60.0 };
			const double displays[] = { 48.0, 50.0, 59.94, 60.0, 100.0, 120.0, 144.0 };
			for (double sh : sources)
				for (double dh : displays)
					for (size_t q = 0; q <= 12; ++q)
						for (int c = 0; c < 2; ++c)
							for (size_t f = 0; f <= kBudgetMinQueued; ++f)
								for (int pol = 0; pol < 3; ++pol)
								{
									const BudgetDecision a = FitDelayBudget(1.0 / sh, 1.0 / dh, q, c != 0);
									const BudgetDecision b = FitDelayBudget(1.0 / sh, 1.0 / dh, q, c != 0, f,
										static_cast<FloorPolicy>(pol));
									Assert::IsFalse(b.floorCompetes);
									Assert::AreEqual(size_t(0), b.raisedQueueFrames);
									const std::wstring n = Name(sh, dh) + L" q " + std::to_wstring(q) + L" f " + std::to_wstring(f);
									Assert::AreEqual(a.fits, b.fits, n.c_str());
									Assert::AreEqual(a.creditFrames, b.creditFrames, n.c_str());
									Assert::AreEqual(a.leadMs, b.leadMs, n.c_str());
									Assert::AreEqual(a.budgetMs, b.budgetMs, n.c_str());
									Assert::AreEqual(a.totalMs, b.totalMs, n.c_str());
									Assert::AreEqual(std::string(a.reason), std::string(b.reason), n.c_str());
									Assert::IsFalse(b.floorCompetes, n.c_str());
									Assert::AreEqual(b.totalMs, b.realTotalMs, n.c_str());
									Assert::IsTrue(Presenter::FloorReport(b, FloorPolicy::CreditWins).empty(), n.c_str());
								}
		}

		TEST_METHOD(FloorAboveTheMotionDepthCreditWinsReportsTheRealDelay)
		{
			// 24p on 60 Hz: lead 2 extras = 33.3 ms, credit 1 frame; queue 4; motion floor 3,
			// a declared analysis lead 2 -> floor 4 > 4 - 1.
			const double ps = 1.0 / 24.0, pd = 1.0 / 60.0;
			const size_t floorFrames = VpQueueRules::AnalysisFloorFrames(3, 2);
			const BudgetDecision d = FitDelayBudget(ps, pd, 4, true, floorFrames, FloorPolicy::CreditWins);
			const BudgetDecision today = FitDelayBudget(ps, pd, 4, true);
			Assert::IsTrue(d.floorCompetes);
			Assert::AreEqual(today.fits, d.fits, L"CreditWins keeps today's decision");
			Assert::AreEqual(today.creditFrames, d.creditFrames);
			Assert::AreEqual(size_t{ 1 }, d.creditFrames);
			Assert::AreEqual(today.totalMs, d.totalMs);
			Assert::AreEqual((4.0 * ps + 2.0 * pd) * 1000.0, d.realTotalMs, 1e-9, L"the queue stays at the floor");
			Assert::IsTrue(d.realTotalMs > d.budgetMs, L"the real delay exceeds the budget");
			const std::string report = Presenter::FloorReport(d, FloorPolicy::CreditWins);
			Assert::IsTrue(report.find("credit wins") != std::string::npos);
			Assert::IsTrue(report.find("200 ms") != std::string::npos, L"the real delay is shown");

			Presenter p;
			p.analysisFloor.store(floorFrames);
			const BudgetDecision viaPresenter = p.FitBudget(ps, pd, 4, true);
			Assert::AreEqual(d.creditFrames, viaPresenter.creditFrames, L"the default policy is CreditWins");
			Assert::IsFalse(p.UpdateBudget(viaPresenter).veto);
			Assert::AreEqual(size_t{ 1 }, p.budgetCredit);
		}

		TEST_METHOD(FloorAboveTheMotionDepthFloorWinsShrinksTheCreditAndVetoesVisibly)
		{
			const double ps = 1.0 / 24.0, pd = 1.0 / 60.0;
			const size_t floorFrames = VpQueueRules::AnalysisFloorFrames(3, 2);
			const BudgetDecision d = FitDelayBudget(ps, pd, 4, true, floorFrames, FloorPolicy::FloorWins);
			Assert::IsTrue(d.floorCompetes);
			Assert::IsFalse(d.fits, L"the frames the floor leaves do not cover the lead");
			Assert::AreEqual(size_t{ 0 }, d.creditFrames, L"the credit shrinks to what the floor leaves");
			Assert::AreEqual(std::string("the analysis floor keeps the frames the lead needs"), std::string(d.reason));
			Assert::IsTrue(Presenter::FloorReport(d, FloorPolicy::FloorWins).find("vetoed") != std::string::npos);

			Presenter p;
			p.analysisFloor.store(floorFrames);
			p.floorPolicy = FloorPolicy::FloorWins;
			const PresenterBudgetChange change = p.UpdateBudget(p.FitBudget(ps, pd, 4, true));
			Assert::IsTrue(change.veto && change.changed);
			Assert::AreEqual(size_t{ 0 }, p.budgetCredit);

			// A queue long enough for both: no competition, the credit as today.
			const BudgetDecision longer = FitDelayBudget(ps, pd, 6, true, floorFrames, FloorPolicy::FloorWins);
			Assert::IsFalse(longer.floorCompetes);
			Assert::IsTrue(longer.fits);
			Assert::AreEqual(size_t{ 1 }, longer.creditFrames);
		}

		TEST_METHOD(AvrTier200MsAt24p)
		{
			// The 200 ms AVR tier at 24p: the whole frames inside it (4 = 166.7 ms); a TD lead 3
			// declares floor 5, capped at the queue. Both policies report; FloorWins vetoes.
			const double ps = 1.0 / 24.0, pd = 1.0 / 60.0;
			const size_t q = static_cast<size_t>(std::floor(0.200 / ps + 1e-9));
			Assert::AreEqual(size_t{ 4 }, q);
			const size_t floorFrames = VpQueueRules::AnalysisFloorFrames(MotionAhead::QueueFramesFor(2), 3);
			Assert::AreEqual(size_t{ 5 }, floorFrames);
			const BudgetDecision credit = FitDelayBudget(ps, pd, q, true, floorFrames, FloorPolicy::CreditWins);
			Assert::IsTrue(credit.fits && credit.floorCompetes);
			Assert::IsTrue(credit.totalMs <= 200.0 + 0.5, L"the counted delay fits the tier");
			Assert::AreEqual((4.0 * ps + 2.0 * pd) * 1000.0, credit.realTotalMs, 1e-9);
			Assert::IsFalse(Presenter::FloorReport(credit, FloorPolicy::CreditWins).empty(), L"visible");
			const BudgetDecision floorWins = FitDelayBudget(ps, pd, q, true, floorFrames, FloorPolicy::FloorWins);
			Assert::IsFalse(floorWins.fits);
			Assert::IsTrue(floorWins.totalMs <= floorWins.budgetMs + floorWins.leadMs + 1e-9);
			Assert::IsFalse(Presenter::FloorReport(floorWins, FloorPolicy::FloorWins).empty(), L"visible");
			// The queue rule keeps the floor (capped at the target) in both.
			Assert::AreEqual(q, VpQueueRules::CombineQueueTarget(q, credit.creditFrames, floorFrames, true));
			// Audit SHOULD 2 (f445678ad cap, TD design (a)4): the floor the host now passes is capped at the desired queue (5 -> 4).
			// CreditWins still fits (never a TD veto); FloorWins keeps its definition: credit q - max(4, 3) = 0 < 1 wanted, a veto.
			const size_t capped = VpQueueRules::AnalysisFloorFrames(MotionAhead::QueueFramesFor(2), 3, q, false);
			Assert::AreEqual(size_t{ 4 }, capped);
			const BudgetDecision cappedCredit = FitDelayBudget(ps, pd, q, true, capped, FloorPolicy::CreditWins);
			Assert::IsTrue(cappedCredit.fits && cappedCredit.floorCompetes);
			Assert::AreEqual((4.0 * ps + 2.0 * pd) * 1000.0, cappedCredit.realTotalMs, 1e-9);
			Assert::IsFalse(FitDelayBudget(ps, pd, q, true, capped, FloorPolicy::FloorWins).fits);
		}

		// S1 amendment (TD design (a)4/(b)6): the floor is capped at the desired queue (200 ms at
		// 24p = 4 frames, 3 ahead: a TD lead 3 is given what the queue holds, never a veto); the
		// RaiseQueue choice leaves it uncapped.
		TEST_METHOD(TheFloorIsCappedAtTheDesiredQueueUnlessRaised)
		{
			const double ps = 1.0 / 24.0;
			const size_t q = static_cast<size_t>(std::floor(0.200 / ps + 1e-9));
			Assert::AreEqual(size_t(4), q);
			Assert::AreEqual(size_t(4), VpQueueRules::AnalysisFloorFrames(3, 3, q, false), L"capped at the desired queue");
			Assert::AreEqual(size_t(5), VpQueueRules::AnalysisFloorFrames(3, 3, q, true), L"RaiseQueue: uncapped");
			Assert::AreEqual(size_t(5), VpQueueRules::AnalysisFloorFrames(3, 3, 0, false), L"desired not known: no cap");
			Assert::AreEqual(size_t(3), VpQueueRules::AnalysisFloorFrames(3, 0, q, false), L"the motion floor as today");
			for (size_t m = 0; m <= 8; ++m)
				for (unsigned l = 0; l <= 6; ++l)
					for (size_t d = 0; d <= 10; ++d)
					{
						const size_t capped = VpQueueRules::AnalysisFloorFrames(m, l, d, false);
						const size_t raw = VpQueueRules::AnalysisFloorFrames(m, l);
						Assert::AreEqual(d == 0 ? raw : (std::min)(raw, d), capped);
						Assert::AreEqual(raw, VpQueueRules::AnalysisFloorFrames(m, l, d, true));
					}
			// The capped floor never vetoes the credit by itself under the default policy.
			const BudgetDecision dflt = FitDelayBudget(ps, 1.0 / 60.0, q, true, VpQueueRules::AnalysisFloorFrames(3, 3, q, false),
				FloorPolicy::CreditWins);
			Assert::IsTrue(dflt.fits);
			Assert::AreEqual(size_t(0), dflt.raisedQueueFrames);
		}

		TEST_METHOD(CombineQueueTargetRaiseOffIsTodaysRule)
		{
			for (size_t desired = 0; desired <= 12; ++desired)
				for (size_t credit = 0; credit <= 3; ++credit)
					for (size_t floor = 0; floor <= 14; ++floor)
						for (int fixes = 0; fixes < 2; ++fixes)
						{
							const size_t caps[] = { 0, 8, 16 };
							for (size_t cap : caps)
							{
								const size_t today = VpQueueRules::CombineQueueTarget(desired, credit, floor, fixes != 0);
								Assert::AreEqual(today, VpQueueRules::CombineQueueTarget(desired, credit, floor, fixes != 0, false, cap));
								const size_t raised = VpQueueRules::CombineQueueTarget(desired, credit, floor, fixes != 0, true, cap);
								Assert::IsTrue(raised >= today);
								if (!fixes)
									Assert::AreEqual(today, raised, L"no queue_timing_fixes: no floor, nothing raised");
								else
								{
									const size_t f = cap > 0 ? (std::min)(floor, cap) : floor;
									Assert::AreEqual((std::max)(today, f), raised);
									if (cap > 0)
										Assert::IsTrue(raised <= (std::max)(today, cap), L"never above capacity");
								}
							}
						}
		}

		TEST_METHOD(RaiseQueueKeepsTheCreditAndReportsTheRaisedQueue)
		{
			const double ps = 1.0 / 24.0, pd = 1.0 / 60.0;
			const size_t floorFrames = VpQueueRules::AnalysisFloorFrames(3, 3, 4, true);
			Assert::AreEqual(size_t(5), floorFrames);
			const BudgetDecision today = FitDelayBudget(ps, pd, 4, true);
			const BudgetDecision d = FitDelayBudget(ps, pd, 4, true, floorFrames, FloorPolicy::RaiseQueue);
			Assert::AreEqual(today.fits, d.fits);
			Assert::AreEqual(today.creditFrames, d.creditFrames, L"the credit as today");
			Assert::AreEqual(today.totalMs, d.totalMs);
			Assert::IsTrue(d.floorCompetes);
			Assert::AreEqual(size_t(5), d.raisedQueueFrames);
			Assert::AreEqual(size_t(4), d.queueFrames);
			Assert::AreEqual((5.0 * ps + PlannedLead(ps, pd)) * 1000.0, d.realTotalMs, 1e-9);
			const std::string report = Presenter::FloorReport(d, FloorPolicy::RaiseQueue);
			Assert::IsTrue(report.find("raises the queue above the desired 4 frames") != std::string::npos);
			// Not raised (the floor inside the queue): the credit-wins line.
			const BudgetDecision inside = FitDelayBudget(ps, pd, 4, true, 4, FloorPolicy::RaiseQueue);
			Assert::AreEqual(size_t(0), inside.raisedQueueFrames);
			Assert::IsTrue(Presenter::FloorReport(inside, FloorPolicy::RaiseQueue).find("the credit wins") != std::string::npos);
		}

		// P6-rest audit S1: the two RaiseQueue switches (the queue target's VpFixedBudgetPolicy::SetRaiseQueueForAnalysis and
		// the budget's Presenter::floorPolicy = RaiseQueue) agree: whenever the budget reports a raised queue the queue
		// target is that queue, and the reverse; both are capped at the queue's capacity (0 = no cap), and the reported
		// real delay is the raised queue's.
		TEST_METHOD(TheTwoRaiseQueueSwitchesAgreeOnTheRaisedQueue)
		{
			const double ps = 1.0 / 24.0, pd = 1.0 / 60.0;
			VpQueueTiming::VpFixedBudgetPolicy policy;
			policy.SetRaiseQueueForAnalysis(true);
			Presenter p;
			p.floorPolicy = FloorPolicy::RaiseQueue;
			size_t compared = 0, raisedSeen = 0;
			for (size_t q = 3; q <= 8; ++q)
				for (size_t floorFrames = 0; floorFrames <= 12; ++floorFrames)
					for (size_t cap = 0; cap <= 10; ++cap)
					{
						if (cap > 0 && cap < q)
							continue;   // a capacity is never below the desired queue the host clamps to it
						p.analysisFloor.store(floorFrames);
						p.queueCapacity.store(cap);
						const BudgetDecision d = p.FitBudget(ps, pd, q, true);
						if (d.creditFrames == 0)
							continue;   // the credit path not taken: no queue decision to compare
						QueueTimingPolicy::TargetContext c;
						c.useFrameQueue = true;
						c.capacity = cap;
						c.cadenceScaledDepth = q;
						c.renderAheadCreditFrames = 0;   // the raise compared on the queue the floor holds
						c.lookaheadFloor = floorFrames;
						const size_t target = policy.QueueTarget(c);
						Assert::AreEqual(d.raisedQueueFrames > 0, target > q, L"both raise or neither");
						if (d.raisedQueueFrames > 0)
						{
							Assert::AreEqual(target, d.raisedQueueFrames, L"the same raised queue");
							Assert::IsTrue(cap == 0 || d.raisedQueueFrames <= cap, L"never above capacity");
							Assert::AreEqual((double(d.raisedQueueFrames) * ps + PlannedLead(ps, pd)) * 1000.0, d.realTotalMs, 1e-9,
								L"the real delay is the raised queue's");
							++raisedSeen;
						}
						++compared;
					}
			Assert::IsTrue(compared > 100 && raisedSeen > 10, L"the sweep compared raised and unraised cases");
		}

		// S1 amendment (TD design (b)6): GateCosts' spare-slot GPU ms is additive in the average
		// check, absent from the single-frame check, 0 = today.
		TEST_METHOD(TheSpareSlotCostIsAdditiveInTheAverageOnly)
		{
			GateInput in;
			in.sourcePeriod = 1.0 / 24.0;
			in.displayPeriod = 1.0 / 60.0;
			in.costs.newFrameMs = 10.0;
			in.costs.extraMs = 4.0;
			in.costs.estimateMs = 1.0;
			const double base = FrameCostMs(in, 0);
			const bool fitsBase = Fits(in, 0, in.utilisation);
			Assert::IsTrue(fitsBase);
			in.costs.spareSlotMs = 0.0;
			Assert::AreEqual(base, FrameCostMs(in, 0), L"0 = today exactly");
			in.costs.spareSlotMs = 2.5;
			Assert::AreEqual(base + 2.5, FrameCostMs(in, 0), 1e-12);
			in.costs.spareSlotMs = in.utilisation * 1000.0 * in.sourcePeriod;   // the whole average budget
			Assert::IsFalse(Fits(in, 0, in.utilisation), L"the average check sees it");
			// The single-frame check alone: an average budget so wide only it can fail.
			GateInput single = in;
			single.costs.spareSlotMs = 0.0;
			single.costs.newFrameMs = 60.0;
			const bool a = Fits(single, 0, 100.0);
			single.costs.spareSlotMs = 30.0;
			Assert::AreEqual(a, Fits(single, 0, 100.0), L"the single-frame check does not see it");

			Presenter p;
			PresenterGateFrame f;
			f.sourcePeriod = in.sourcePeriod;
			f.displayPeriod = in.displayPeriod;
			Assert::AreEqual(0.0, p.UpdateGate(1.0, f).input.costs.spareSlotMs, L"default none");
			p.spareSlotMs.store(1.5);
			Assert::AreEqual(1.5, p.UpdateGate(2.0, f).input.costs.spareSlotMs, L"the Presenter's input reaches the gate");
		}

		// Retro gate F2: the Presenter and its epoch key on render_ahead OR TD; TD off is today's rule.
		TEST_METHOD(ThePresenterAndItsEpochKeyOnRenderAheadOrTemporalDetail)
		{
			// TD off: Active and the epoch follow render_ahead alone, as before.
			for (int before = 0; before < 2; ++before)
				for (int now = 0; now < 2; ++now)
				{
					Presenter p;
					Assert::IsTrue(p.epoch.Changed(1, 2.5), L"the first call starts the epoch");
					Assert::IsFalse(p.epoch.Changed(1, 2.5), L"settled epoch");
					const bool on = p.ActivatesOn(before != 0, now != 0);
					Assert::AreEqual(before == 0 && now != 0, on, L"TD off: today's render_ahead switched-on rule");
					Assert::AreEqual(on, p.epoch.Changed(1, 2.5), L"the epoch restarts exactly when the Presenter switches on");
					Assert::AreEqual(now != 0, p.Active(now != 0), L"TD off: Active is render_ahead");
				}

			// TD on with render_ahead off: active, and switching TD on starts the gate again.
			Presenter p;
			p.epoch.Changed(7, 2.5);
			p.SetTemporalDetailOn(true, false);
			Assert::IsTrue(p.Active(false), L"TD on: the Presenter runs without render_ahead");
			Assert::IsTrue(p.epoch.Changed(7, 2.5), L"TD switched on: a new epoch");
			Assert::IsFalse(p.epoch.Changed(7, 2.5));
			// render_ahead switched on while TD is on: the Presenter was already on, the epoch stands.
			Assert::IsFalse(p.ActivatesOn(false, true));
			Assert::IsFalse(p.epoch.Changed(7, 2.5), L"already active: no reset");
			// TD switched on while render_ahead is on: no reset either.
			Presenter q;
			q.epoch.Changed(3, 2.0);
			q.SetTemporalDetailOn(true, true);
			Assert::IsFalse(q.epoch.Changed(3, 2.0), L"render_ahead on already: no reset");
			// TD off again: back to render_ahead alone; the budget veto still wins.
			q.SetTemporalDetailOn(false, true);
			Assert::IsFalse(q.Active(false));
			q.budgetVeto = true;
			Assert::IsFalse(q.Active(true), L"the budget veto applies to both switches");
			q.SetTemporalDetailOn(true, false);
			Assert::IsFalse(q.Active(false), L"the budget veto applies with TD on");
		}
	};

	// P6 rest seam rework: the Presenter's after-present step as the module-side body of the
	// S5 seam (R12 AfterPresent; wired by Phase 3, refs/108), and its own statistics read
	// (refs/108 addendum: HA-R13 stays unwired; refs/112:24).
	namespace
	{
		// A swapchain whose frame statistics the test drives. A vsync shows the oldest queued
		// present; `shown` records which refresh each present id first showed on. With
		// tickOnRead, one vsync passes before every GetFrameStatistics call after the first.
		class FakeStatisticsSwapchain final : public IDXGISwapChain
		{
		public:
			HRESULT result = S_OK;
			UINT presentCount = 0, presentRefreshCount = 0, syncRefreshCount = 0;
			LONGLONG syncQpc = 0;
			LONGLONG periodQpc = 166667;
			bool tickOnRead = false;
			UINT queuedPresents = 0;
			std::vector<std::pair<UINT, UINT>> shown;
			int reads = 0;

			void Vsync()
			{
				++syncRefreshCount;
				syncQpc += periodQpc;
				if (queuedPresents > 0)
				{
					--queuedPresents;
					++presentCount;
					presentRefreshCount = syncRefreshCount;
					shown.emplace_back(presentCount, presentRefreshCount);
				}
			}
			UINT RefreshOf(UINT id) const
			{
				for (const auto& s : shown)
					if (s.first == id)
						return s.second;
				return 0;
			}

			HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* stats) override
			{
				++reads;
				if (tickOnRead && reads > 1)
					Vsync();
				if (FAILED(result))
					return result;
				stats->PresentCount = presentCount;
				stats->PresentRefreshCount = presentRefreshCount;
				stats->SyncRefreshCount = syncRefreshCount;
				stats->SyncQPCTime.QuadPart = syncQpc;
				stats->SyncGPUTime.QuadPart = 0;
				return S_OK;
			}
			HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override { *count = presentCount + queuedPresents; return S_OK; }
			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = nullptr; return E_NOINTERFACE; }
			ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
			ULONG STDMETHODCALLTYPE Release() override { return 1; }
			HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { ++queuedPresents; return S_OK; }
			HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void**) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
			HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
		};

		// FROZEN COPY of the renderer's ObservePresent statistics mapping
		// (LibplaceboVideoRenderer.cpp ObservePresent at b6bdfc9fb): the fields the
		// presentation sample takes from one GetFrameStatistics call.
		struct LegacySample
		{
			bool available = false, disjoint = false;
			int32_t frameStatisticsResult = 0;
			uint32_t presentCount = 0, presentRefreshCount = 0, syncRefreshCount = 0;
			int64_t syncQpc = 0;
		};
		LegacySample LegacyObservePresentStatistics(IDXGISwapChain* nativeSwapchain)
		{
			LegacySample sample;
			if (nativeSwapchain)
			{
				DXGI_FRAME_STATISTICS statistics{};
				const HRESULT statisticsResult = nativeSwapchain->GetFrameStatistics(&statistics);
				if (statisticsResult == DXGI_ERROR_FRAME_STATISTICS_DISJOINT)
				{
					sample.frameStatisticsResult = static_cast<int32_t>(statisticsResult);
					sample.disjoint = true;
				}
				else if (SUCCEEDED(statisticsResult))
				{
					sample.available = true;
					sample.presentCount = statistics.PresentCount;
					sample.presentRefreshCount = statistics.PresentRefreshCount;
					sample.syncRefreshCount = statistics.SyncRefreshCount;
					sample.syncQpc = statistics.SyncQPCTime.QuadPart;
				}
				else
					sample.frameStatisticsResult = static_cast<int32_t>(statisticsResult);
			}
			return sample;
		}

	}

	TEST_CLASS(PresenterAfterPresentTests)
	{
	public:
		// Direct behavioral specification for PresenterAfterPresent across Extras and Plain branches
		// (P7-15: retired copied-code LegacyHost / LegacyPresentBlock oracle).
		TEST_METHOD(AfterPresentEnforcesExtrasAndPlainBranchContracts)
		{
			// 1. Extras path (AfterLastExtra & NoExtras) when uncommitted: breaks active chain and zeroes lead.
			for (AfterPresentKind kind : { AfterPresentKind::AfterLastExtra, AfterPresentKind::NoExtras })
			{
				Presenter p;
				PresenterCommit c;
				c.nextFirstVsync = 10.05;
				c.nextInterval = 3;
				p.Commit(c, { { 1u, 10.02 } });
				p.BeginFrame(); // committed = false while schedule is still active
				p.targetLeadMs = 15.0;
				AfterPresentFacts f;
				f.kind = kind;
				f.targetTimingKnown = true;
				f.hostTargetLeadMs = 8.0;
				f.openLoop = true;
				f.now = 10.0;
				const AfterPresentResult r = PresenterAfterPresent(p, f, nullptr);
				Assert::IsTrue(r.ran);
				Assert::IsTrue(r.broke, L"uncommitted extras path must break the chain");
				Assert::IsFalse(r.committed);
				Assert::IsFalse(p.schedule.Active());
				Assert::AreEqual(1, p.mainInterval);
				Assert::AreEqual(0.0, r.estimatedLeadMs, 1e-9);
				Assert::IsFalse(r.statistics.read, L"no swapchain: no read");
			}

			// 2. Extras path when committed + targetTimingKnown: raise-only targetLeadMs contract.
			{
				Presenter p;
				PresenterCommit c;
				c.nextFirstVsync = 20.05;
				c.nextInterval = 2;
				p.Commit(c, { { 2u, 20.02 } });
				p.targetLeadMs = 24.0;
				AfterPresentFacts f;
				f.kind = AfterPresentKind::AfterLastExtra;
				f.targetTimingKnown = true;
				f.hostTargetLeadMs = 12.0;
				f.openLoop = true;
				f.now = 20.0;
				const AfterPresentResult raised = PresenterAfterPresent(p, f, nullptr);
				Assert::IsTrue(raised.ran && !raised.broke && raised.committed);
				Assert::IsTrue(raised.raised && raised.targetLeadMs == 24.0,
					L"known timing with targetLeadMs > hostTargetLeadMs must raise host lead");
				Assert::AreEqual(0.0, raised.estimatedLeadMs, 1e-9, L"known timing must not publish open-loop estimate");

				// Negative control: when p.targetLeadMs <= hostTargetLeadMs, lead is NOT lowered or raised.
				f.hostTargetLeadMs = 30.0;
				const AfterPresentResult notRaised = PresenterAfterPresent(p, f, nullptr);
				Assert::IsFalse(notRaised.raised, L"must not raise when presenter lead <= host lead");
				Assert::AreEqual(0.0, notRaised.targetLeadMs, 1e-9);
			}

			// 3. Extras path when committed + !targetTimingKnown: open-loop publishes estimatedLeadMs, closed-loop publishes 0.
			{
				Presenter p;
				PresenterCommit c;
				c.nextFirstVsync = 30.05;
				c.nextInterval = 2;
				p.Commit(c, { { 3u, 30.02 } });
				p.targetLeadMs = 18.5;
				AfterPresentFacts f;
				f.kind = AfterPresentKind::NoExtras;
				f.targetTimingKnown = false;
				f.openLoop = true;
				f.now = 30.0;
				const AfterPresentResult open = PresenterAfterPresent(p, f, nullptr);
				Assert::IsTrue(open.ran && !open.broke && open.committed);
				Assert::AreEqual(18.5, open.estimatedLeadMs, 1e-9);
				Assert::AreEqual(18.5, p.estimatedLeadMs.load(), 1e-9);

				// Negative control: closed-loop publishes 0.0.
				f.openLoop = false;
				const AfterPresentResult closed = PresenterAfterPresent(p, f, nullptr);
				Assert::AreEqual(0.0, closed.estimatedLeadMs, 1e-9);
				Assert::AreEqual(0.0, p.estimatedLeadMs.load(), 1e-9);
			}

			// 4. Plain branch: breaks active chain iff rendered && submitted; negative controls preserve chain.
			{
				Presenter p;
				PresenterCommit c;
				c.nextFirstVsync = 40.05;
				c.nextInterval = 2;
				p.Commit(c, { { 4u, 40.02 } });
				AfterPresentFacts f;
				f.kind = AfterPresentKind::Plain;
				f.now = 40.0;

				// Negative controls: !rendered or !submitted must NOT break the chain.
				f.rendered = false; f.submitted = true;
				Assert::IsFalse(PresenterAfterPresent(p, f, nullptr).broke);
				Assert::IsTrue(p.schedule.Active());

				f.rendered = true; f.submitted = false;
				Assert::IsFalse(PresenterAfterPresent(p, f, nullptr).broke);
				Assert::IsTrue(p.schedule.Active());

				// Positive: rendered && submitted breaks the plain chain.
				f.rendered = true; f.submitted = true;
				const AfterPresentResult plainBreak = PresenterAfterPresent(p, f, nullptr);
				Assert::IsTrue(plainBreak.ran && plainBreak.broke);
				Assert::IsFalse(p.schedule.Active());
				Assert::AreEqual(1, p.mainInterval);
			}
		}

		// Original pathway, from the host's facts or the Presenter's own fact: the handler leaves the
		// Presenter and the swapchain untouched.
		TEST_METHOD(TheOriginalPathwayDoesNothing)
		{
			Presenter p;
			PresenterCommit c;
			c.nextFirstVsync = 1.0;
			c.nextInterval = 3;
			p.Commit(c, {});
			p.targetLeadMs = 12.0;
			FakeStatisticsSwapchain chain;
			chain.presentCount = 7;
			AfterPresentFacts f;
			f.originalPathway = true;
			f.kind = AfterPresentKind::Plain;
			f.rendered = f.submitted = true;
			const AfterPresentResult r = PresenterAfterPresent(p, f, &chain);
			Assert::IsFalse(r.ran);
			Assert::IsFalse(r.broke);
			Assert::AreEqual(0, chain.reads, L"no statistics read");
			Assert::IsTrue(p.schedule.Active(), L"the chain stands");
			Assert::AreEqual(3, p.mainInterval);
			Assert::AreEqual(12.0, p.targetLeadMs);
			Assert::IsTrue(p.mainRefresh.empty());
			// The Presenter's own fact (PHASE1 SetOriginalPathway), with the host's facts not saying so.
			Presenter q;
			q.Commit(c, {});
			Assert::IsTrue(q.SetOriginalPathway(true, 2.0));
			q.targetLeadMs = 12.0;
			q.estimatedLeadMs.store(5.0);
			q.NoteMainRefresh(6, 20);
			const bool active = q.schedule.Active();
			const int interval = q.mainInterval;
			FakeStatisticsSwapchain other;
			other.presentCount = 7;
			other.presentRefreshCount = 21;
			const AfterPresentKind kinds[] = { AfterPresentKind::AfterLastExtra, AfterPresentKind::NoExtras, AfterPresentKind::Plain };
			for (AfterPresentKind kind : kinds)
			{
				AfterPresentFacts g;
				g.kind = kind;
				g.rendered = g.submitted = true;
				g.targetTimingKnown = true;
				g.openLoop = true;
				const AfterPresentResult s = PresenterAfterPresent(q, g, &other);
				Assert::IsFalse(s.ran);
				Assert::IsFalse(s.broke);
				Assert::IsFalse(s.statistics.read);
			}
			Assert::AreEqual(0, other.reads, L"no statistics read");
			Assert::AreEqual(active, q.schedule.Active(), L"the schedule unchanged");
			Assert::AreEqual(interval, q.mainInterval);
			Assert::AreEqual(12.0, q.targetLeadMs);
			Assert::AreEqual(5.0, q.estimatedLeadMs.load());
			Assert::AreEqual<size_t>(1, q.mainRefresh.size(), L"no bookkeeping");
			Assert::IsTrue(q.idsSwapchain == nullptr);
		}

		// refs/108 addendum proof (refs/112:24 ESTIMATE): the statistics the AfterPresent handler
		// reads are what the renderer's ObservePresent takes from the same swapchain - same call,
		// same fields, same success / disjoint / failure split - whenever no vsync passes between
		// the two reads.
		TEST_METHOD(TheHandlersStatisticsMatchObservePresent)
		{
			const HRESULT results[] = { S_OK, DXGI_ERROR_FRAME_STATISTICS_DISJOINT, DXGI_ERROR_UNSUPPORTED,
				DXGI_ERROR_INVALID_CALL, E_FAIL };
			std::mt19937 rng(112u);
			std::uniform_int_distribution<UINT> n(0, 100000);
			for (HRESULT hr : results)
				for (int i = 0; i < 200; ++i)
				{
					FakeStatisticsSwapchain chain;
					chain.result = hr;
					chain.presentCount = n(rng);
					chain.presentRefreshCount = n(rng);
					chain.syncRefreshCount = chain.presentRefreshCount + n(rng) % 5;
					chain.syncQpc = static_cast<LONGLONG>(n(rng)) * 1000;
					const LegacySample legacy = LegacyObservePresentStatistics(&chain);
					Presenter p;
					AfterPresentFacts f;
					f.kind = AfterPresentKind::NoExtras;
					const AfterPresentResult r = PresenterAfterPresent(p, f, &chain);
					Assert::AreEqual(2, chain.reads, L"one read each");
					Assert::IsTrue(r.statistics.read);
					Assert::AreEqual(legacy.available, r.statistics.available);
					Assert::AreEqual(legacy.disjoint, r.statistics.disjoint);
					if (!legacy.available)
						Assert::AreEqual(legacy.frameStatisticsResult, static_cast<int32_t>(r.statistics.result));
					Assert::AreEqual(legacy.presentCount, r.statistics.presentCount);
					Assert::AreEqual(legacy.presentRefreshCount, r.statistics.presentRefreshCount);
					Assert::AreEqual(legacy.syncRefreshCount, r.statistics.syncRefreshCount);
					Assert::AreEqual(legacy.syncQpc, r.statistics.syncQpc);
					// Only an available read reaches the bookkeeping.
					Assert::AreEqual(legacy.available, r.notedMainRefresh);
					Assert::AreEqual<size_t>(legacy.available ? 1 : 0, p.mainRefresh.size());
				}
			// No swapchain: neither reads.
			Presenter p;
			const AfterPresentResult r = PresenterAfterPresent(p, AfterPresentFacts(), nullptr);
			Assert::IsFalse(r.statistics.read);
			Assert::IsFalse(LegacyObservePresentStatistics(nullptr).available);
		}

		// The limit of that proof, stated as a test: when a vsync passes between ObservePresent's
		// read and the handler's (real hardware, the extras' presents in between), the two reads
		// differ - the handler's is newer, never older, and its (present, refresh) pair is one
		// the display really showed. So the handler's bookkeeping stays correct; it is NOT a copy
		// of the sample ObservePresent returned.
		TEST_METHOD(AVsyncBetweenTheReadsGivesANewerConsistentPair)
		{
			std::mt19937 rng(25945u);
			std::uniform_int_distribution<int> presents(0, 3);
			unsigned long long differed = 0;
			for (int i = 0; i < 500; ++i)
			{
				FakeStatisticsSwapchain chain;
				for (int s = 0; s < 1 + i % 7; ++s) { chain.Present(1, 0); chain.Vsync(); }
				for (int q = presents(rng); q > 0; --q)
					chain.Present(1, 0);   // the extras, queued after the main present
				chain.tickOnRead = true;   // one vsync passes before the handler reads
				const LegacySample legacy = LegacyObservePresentStatistics(&chain);
				Presenter p;
				const AfterPresentResult r = PresenterAfterPresent(p, AfterPresentFacts(), &chain);
				Assert::IsTrue(legacy.available && r.statistics.available);
				Assert::AreEqual(legacy.syncRefreshCount + 1, r.statistics.syncRefreshCount, L"one vsync later");
				Assert::IsTrue(r.statistics.syncQpc > legacy.syncQpc);
				Assert::IsTrue(r.statistics.presentCount >= legacy.presentCount, L"never older");
				Assert::AreEqual(chain.RefreshOf(r.statistics.presentCount), r.statistics.presentRefreshCount,
					L"the pair is one the display showed");
				if (r.statistics.presentCount != legacy.presentCount)
					++differed;
				Assert::AreEqual<size_t>(1, p.mainRefresh.size());
				Assert::AreEqual(r.statistics.presentRefreshCount, p.mainRefresh.back().second);
			}
			Assert::IsTrue(differed > 100, L"the newer present was seen");
		}

		// The bookkeeping is idempotent: the extras path's own note (still in the renderer until
		// the present clusters move) and the handler's note of the same present keep one entry;
		// an extra's present id is never kept as a main present's refresh; a new swapchain
		// starts the ids again.
		TEST_METHOD(TheBookkeepingIsIdempotentWithTheExtrasPathsNote)
		{
			FakeStatisticsSwapchain chain;
			chain.presentCount = 40;
			chain.presentRefreshCount = 100;
			Presenter p;
			p.NoteIdsSwapchain(static_cast<IDXGISwapChain*>(&chain));
			p.NoteStatisticsPresent(40, 100);   // the extras path's note (renderer, PresentDejudderExtras)
			const AfterPresentResult r = PresenterAfterPresent(p, AfterPresentFacts(), &chain);
			Assert::IsTrue(r.statistics.available);
			Assert::IsFalse(r.notedMainRefresh);
			Assert::AreEqual<size_t>(1, p.mainRefresh.size());
			// An extra's id.
			p.NoteExtraPresent(41);
			chain.presentCount = 41;
			chain.presentRefreshCount = 101;
			Assert::IsFalse(PresenterAfterPresent(p, AfterPresentFacts(), &chain).notedMainRefresh);
			Assert::AreEqual<size_t>(1, p.mainRefresh.size());
			// The next main present.
			chain.presentCount = 42;
			chain.presentRefreshCount = 103;
			Assert::IsTrue(PresenterAfterPresent(p, AfterPresentFacts(), &chain).notedMainRefresh);
			Assert::AreEqual<size_t>(2, p.mainRefresh.size());
			Assert::AreEqual(103u, p.mainRefresh.back().second);
			// Another swapchain: the ids start again.
			FakeStatisticsSwapchain other;
			other.presentCount = 1;
			other.presentRefreshCount = 5;
			Assert::IsTrue(PresenterAfterPresent(p, AfterPresentFacts(), &other).notedMainRefresh);
			Assert::AreEqual<size_t>(1, p.mainRefresh.size());
			Assert::IsTrue(p.extraIds.empty());
			Assert::IsTrue(p.idsSwapchain == static_cast<const void*>(static_cast<IDXGISwapChain*>(&other)));
		}

		// D2 (doc 91 C :67; 67v2 s5.6 / s10; 102 tab V5(b)): what TD needs from the Presenter,
		// checked in one place before the API is frozen - the analysis floor (declared lead + 2)
		// reaches the delay budget; the 4-ahead design point fits when the queue may be raised
		// (RaiseQueue), capped by the capacity; spare-slot GPU work is priced additively; the
		// Presenter runs and restarts its epoch with TD on and render_ahead off; and the
		// after-present step neither renders nor presents (it only decides and books), so a
		// check of frame N+1 before its present is not foreclosed.
		TEST_METHOD(ThePresenterServesTemporalDetailNeedsDoc91C67)
		{
			const double ps = 1.0 / 24.0, pd = 1.0 / 60.0;
			// The 4-ahead point: declared lead 4 -> floor 6 (A shown, 4 ahead, one arriving).
			const size_t floor = VpQueueRules::AnalysisFloorFrames(3, 4);
			Assert::AreEqual<size_t>(6, floor);
			Presenter p;
			p.analysisFloor.store(floor);
			// Today's policy: the floor reaches the budget, the queue is not raised.
			const BudgetDecision kept = p.FitBudget(ps, pd, 5, true);
			Assert::AreEqual<size_t>(6, kept.floorFrames, L"the floor reaches the budget");
			Assert::IsTrue(kept.creditFrames > 0, L"the credit branch ran");
			Assert::AreEqual<size_t>(0, kept.raisedQueueFrames);
			// RaiseQueue: the 4-ahead floor fits above the desired 5 frames, within the capacity.
			p.floorPolicy = FloorPolicy::RaiseQueue;
			p.queueCapacity.store(8);
			Assert::AreEqual<size_t>(6, p.FitBudget(ps, pd, 5, true).raisedQueueFrames, L"the queue rises to the floor");
			Assert::AreEqual<size_t>(6, VpQueueRules::CombineQueueTarget(5, 1, floor, true, true, 8));
			Assert::AreEqual<size_t>(5, VpQueueRules::CombineQueueTarget(5, 1, floor, true, false, 8), L"off: today's cap");
			Assert::AreEqual<size_t>(5, VpQueueRules::CombineQueueTarget(4, 0, floor, true, true, 5), L"capacity caps the raise");
			// Spare-slot work: additive in the gate's input.
			p.spareSlotMs.store(2.0);
			PresenterGateFrame g;
			g.sourcePeriod = ps;
			g.displayPeriod = pd;
			Assert::AreEqual(2.0, p.UpdateGate(1.0, g).input.costs.spareSlotMs);
			// TD on, render_ahead off: the Presenter runs, its epoch restarts.
			Presenter q;
			Assert::IsFalse(q.Active(false));
			Assert::IsTrue(q.epoch.Changed(1, 2.5));
			Assert::IsFalse(q.epoch.Changed(1, 2.5));
			q.SetTemporalDetailOn(true, false);
			Assert::IsTrue(q.Active(false));
			Assert::IsTrue(q.epoch.Changed(1, 2.5), L"a new epoch");
			// The after-present step presents nothing: with a swapchain it only reads the statistics.
			FakeStatisticsSwapchain chain;
			chain.presentCount = 3;
			chain.presentRefreshCount = 9;
			AfterPresentFacts f;
			f.kind = AfterPresentKind::Plain;
			f.rendered = f.submitted = true;
			const AfterPresentResult r = PresenterAfterPresent(q, f, &chain);
			Assert::IsTrue(r.ran);
			Assert::AreEqual(0u, chain.queuedPresents, L"no present made");
			Assert::AreEqual(1, chain.reads, L"one statistics read");
		}
	};

	// W4-1 / GEM-182 (verdict-V6 R2, IC-2 R7): when SkeletonModule connects the ONE OverloadArbiter, Presenter::UpdateGate
	// syncs from ExtrasAllowed without running a second budget timer, preserves extrasConfiguredForArbiter across held extras
	// (preventing 1-frame oscillation), resets cleanly on ResetGate / SetOriginalPathway, and stays bit-exact when disconnected.
	TEST_CLASS(RenderAheadOverloadArbiterSyncTests)
	{
	public:
		static VpSkeleton::SlotBudget ArbiterLoad(double periodMs, double renderMs, double usedMs)
		{
			VpSkeleton::SlotBudget b = {};
			b.periodMs = periodMs;
			b.renderMs = renderMs;
			b.usedMs = usedMs;
			b.budgetMs = periodMs - renderMs - periodMs * 0.1;
			b.measured = true;
			return b;
		}

		TEST_METHOD(OverloadArbiterIsSingleControllerAndStepsTdBeforeExtras)
		{
			const double ps = 1.0 / 24.0, pd = 1.0 / 60.0;
			const int maxExtras = MaxExtras(ps / pd);
			Assert::AreEqual(2, maxExtras);

			Presenter connected;
			Presenter standalone;   // In-test negative control: exact same cost trace with !overloadArbiterConnected
			VpSkeleton::OverloadArbiter arbiter;

			for (int i = 0; i < 12; ++i)
			{
				const double t = -0.5 + i * 0.02;
				connected.newFrameCost.Add(t, 27.0);
				connected.extraCostOwn.Add(t, 7.0);
				connected.estimateCost.Add(t, 2.0);
				standalone.newFrameCost.Add(t, 27.0);
				standalone.extraCostOwn.Add(t, 7.0);
				standalone.estimateCost.Add(t, 2.0);
			}
			connected.SyncOverloadState(true, true);

			const VpSkeleton::SlotBudget overBudget = ArbiterLoad(ps * 1000.0, 30.0, 10.0);   // u > 1.0
			bool sawFillOff = false, sawTd1 = false, sawTd0 = false, sawHold = false;
			bool standaloneDroppedWhileTdActive = false;

			for (int frame = 0; frame <= 216; ++frame)   // 0 .. 9.0 s at 24 Hz
			{
				const double now = frame * ps;
				connected.newFrameCost.Add(now, 27.0);
				connected.extraCostOwn.Add(now, 7.0);
				connected.estimateCost.Add(now, 2.0);
				standalone.newFrameCost.Add(now, 27.0);
				standalone.extraCostOwn.Add(now, 7.0);
				standalone.estimateCost.Add(now, 2.0);

				PresenterGateFrame gf;
				gf.sourcePeriod = ps;
				gf.displayPeriod = pd;
				gf.maxExtras = maxExtras;
				gf.l1Available = true;
				gf.late = (frame == 120);   // single late slip at t = 5.0 s while TD is still stepping down

				const PresenterGateResult rc = connected.UpdateGate(now, gf);
				const PresenterGateResult rs = standalone.UpdateGate(now, gf);
				Assert::IsTrue(connected.extrasConfiguredForArbiter);
				Assert::IsTrue(rc.evaluated);
				Assert::IsFalse(rc.probing);

				const VpSkeleton::OverloadState ov = arbiter.Step(now * 1000.0, overBudget, connected.extrasConfiguredForArbiter, 2);
				connected.SyncOverloadState(true, VpSkeleton::ExtrasAllowed(ov));

				if (ov.step == VpSkeleton::OverloadStep::FillOff)
				{
					sawFillOff = true;
					Assert::AreEqual(0, connected.gate.Level(), L"FillOff: extras must stay at full level 0");
					if (rs.level > 0) standaloneDroppedWhileTdActive = true;
				}
				else if (ov.step == VpSkeleton::OverloadStep::TdStepDown)
				{
					if (ov.tdTier == 1) sawTd1 = true;
					Assert::AreNotEqual(uint8_t(0), ov.tdTier, L"F25: tdTier 0 is never seen during overload");
					Assert::AreEqual(0, connected.gate.Level(), L"TdStepDown: extras must NOT drop while TD steps down");
					Assert::IsFalse(connected.l1);
					if (rs.level > 0) standaloneDroppedWhileTdActive = true;
				}
				else if (ov.step == VpSkeleton::OverloadStep::ExtrasStepDown && rc.level == HoldLevel(maxExtras))
				{
					Assert::IsTrue(sawTd1, L"F25: extras must not step down before TD reaches tier 1");
					if (!sawHold)
					{
						sawHold = true;
						Assert::IsTrue(rc.change.changed);
						Assert::AreEqual(0, rc.change.from);
						Assert::AreEqual(HoldLevel(maxExtras), rc.change.to);
						Assert::AreEqual(std::string("overload arbiter: extras stepped down"), std::string(rc.change.why));
						Assert::IsFalse(connected.l1, L"hold level disables L1 too");
					}
				}
			}

			Assert::IsTrue(sawFillOff && sawTd1 && !sawTd0 && sawHold, L"F25: reached FillOff -> TdStepDown(1) -> ExtrasStepDown (never tdTier 0)");
			Assert::IsTrue(standaloneDroppedWhileTdActive,
				L"Negative control: standalone Gate::Update dropped extras prematurely at 2 s while TD was still active");
		}

		TEST_METHOD(ExtrasConfiguredForArbiterPreventsOscillationAndResetsCleanly)
		{
			const double ps = 1.0 / 24.0, pd = 1.0 / 60.0;
			const int maxExtras = MaxExtras(ps / pd);
			const VpSkeleton::SlotBudget overBudget = ArbiterLoad(ps * 1000.0, 30.0, 10.0);
			const VpSkeleton::SlotBudget underBudget = ArbiterLoad(ps * 1000.0, 12.0, 2.0);   // u < 0.85

			Presenter p;
			VpSkeleton::OverloadArbiter arbiter;
			VpSkeleton::OverloadArbiter naiveSpentTimeArbiter;   // Negative control: feeds extrasSpentTime (false when held)
			p.SyncOverloadState(true, true);

			PresenterGateFrame gf;
			gf.sourcePeriod = ps;
			gf.displayPeriod = pd;
			gf.maxExtras = maxExtras;

			double now = 0.0;
			int naiveGateLevel = 0;
			// Drive to ExtrasStepDown (tdTier = 2 -> 8.5 s over).
			for (int i = 0; i <= 205; ++i, now += ps)
			{
				p.newFrameCost.Add(now, 30.0);
				if (p.gate.Level() < HoldLevel(maxExtras))
					p.extraCostOwn.Add(now, 7.0);
				p.UpdateGate(now, gf);
				const VpSkeleton::OverloadState ov = arbiter.Step(now * 1000.0, overBudget, p.extrasConfiguredForArbiter, 2);
				p.SyncOverloadState(true, VpSkeleton::ExtrasAllowed(ov));

				const bool naiveExtrasSpent = naiveGateLevel < HoldLevel(maxExtras);
				const VpSkeleton::OverloadState nov = naiveSpentTimeArbiter.Step(now * 1000.0, overBudget, naiveExtrasSpent, 2);
				naiveGateLevel = VpSkeleton::ExtrasAllowed(nov) ? 0 : HoldLevel(maxExtras);
			}
			// Sync the held level on the next frame.
			Assert::IsTrue(p.UpdateGate(now, gf).level == HoldLevel(maxExtras));
			now += ps;

			// Hold for 300 frames with ZERO extraCostOwn samples arriving (held extras spend 0 GPU ms), under hold-band load
			// (u = 0.95) so neither Deeper nor Shallower fires by timer — only the !extrasActive rule could cause oscillation.
			const VpSkeleton::SlotBudget holdBand = ArbiterLoad(ps * 1000.0, 0.60 * ps * 1000.0, 0.255 * ps * 1000.0);
			const unsigned long long upBeforeHold = arbiter.StepsUp();
			int gateChangesDuringHold = 0;
			for (int i = 0; i < 300; ++i, now += ps)
			{
				p.newFrameCost.Add(now, 26.0);   // no extraCostOwn added while held
				const PresenterGateResult r = p.UpdateGate(now, gf);
				if (r.change.changed) ++gateChangesDuringHold;
				Assert::IsTrue(p.extrasConfiguredForArbiter, L"cadence still wants extras while gate holds them");
				Assert::AreEqual(HoldLevel(maxExtras), r.level);
				const VpSkeleton::OverloadState ov = arbiter.Step(now * 1000.0, holdBand, p.extrasConfiguredForArbiter, 2);
				p.SyncOverloadState(true, VpSkeleton::ExtrasAllowed(ov));
				Assert::IsTrue(ov.step == VpSkeleton::OverloadStep::ExtrasStepDown);

				const bool naiveExtrasSpent = naiveGateLevel < HoldLevel(maxExtras);
				const VpSkeleton::OverloadState nov = naiveSpentTimeArbiter.Step(now * 1000.0, overBudget, naiveExtrasSpent, 2);
				naiveGateLevel = VpSkeleton::ExtrasAllowed(nov) ? 0 : HoldLevel(maxExtras);
			}
			Assert::AreEqual(0, gateChangesDuringHold, L"zero gate oscillation across 300 held frames");
			Assert::AreEqual(upBeforeHold, arbiter.StepsUp(), L"arbiter never bounced out of ExtrasStepDown");
			Assert::IsTrue(naiveSpentTimeArbiter.StepsUp() >= 2ull,
				L"Negative control: feeding extrasSpentTime instead of extrasConfiguredForArbiter oscillates out of ExtrasStepDown");

			// Recover under budget (5 s under -> ExtrasStepDown -> TdStepDown) and verify clean release + zero oscillation.
			bool released = false;
			int postReleaseChanges = 0;
			for (int i = 0; i < 450; ++i, now += ps)
			{
				p.newFrameCost.Add(now, 12.0);
				p.extraCostOwn.Add(now, 3.0);
				const PresenterGateResult r = p.UpdateGate(now, gf);
				if (r.change.changed)
				{
					if (!released && r.change.to == 0)
					{
						released = true;
						Assert::AreEqual(HoldLevel(maxExtras), r.change.from);
						Assert::AreEqual(std::string("overload arbiter: extras allowed"), std::string(r.change.why));
					}
					else if (released)
					{
						++postReleaseChanges;
					}
				}
				const VpSkeleton::OverloadState ov = arbiter.Step(now * 1000.0, underBudget, p.extrasConfiguredForArbiter, 2);
				p.SyncOverloadState(true, VpSkeleton::ExtrasAllowed(ov));
			}
			Assert::IsTrue(released, L"under-budget recovery restores extras to level 0");
			Assert::AreEqual(0, postReleaseChanges, L"zero oscillation after recovery");

			// Cadence drop to 60p on 60 Hz (maxExtras == 0) clears extrasConfiguredForArbiter.
			PresenterGateFrame matched = gf;
			matched.sourcePeriod = pd;
			matched.maxExtras = 0;
			p.UpdateGate(now, matched);
			Assert::IsFalse(p.extrasConfiguredForArbiter);

			// ResetGate clears extrasConfiguredForArbiter while preserving overloadArbiterConnected.
			p.SyncOverloadState(true, false);
			p.UpdateGate(now + pd, gf);
			Assert::IsTrue(p.extrasConfiguredForArbiter);
			Assert::AreEqual(HoldLevel(maxExtras), p.gate.Level());
			Assert::AreEqual(HoldLevel(maxExtras), p.ResetGate());
			Assert::IsFalse(p.extrasConfiguredForArbiter);
			Assert::IsTrue(p.overloadArbiterConnected, L"ResetGate must not disconnect the arbiter");
			Assert::AreEqual(0, p.gate.Level());

			// SetOriginalPathway(true, now) clears connection, allows extras, clears configured flag, and resets gate.
			p.SyncOverloadState(true, false);
			p.UpdateGate(now + 2.0 * pd, gf);
			Assert::AreEqual(HoldLevel(maxExtras), p.gate.Level());
			Assert::IsTrue(p.SetOriginalPathway(true, now + 3.0 * pd));
			Assert::IsFalse(p.overloadArbiterConnected);
			Assert::IsTrue(p.overloadExtrasAllowed);
			Assert::IsFalse(p.extrasConfiguredForArbiter);
			Assert::AreEqual(0, p.gate.Level());
			const PresenterGateResult origRes = p.UpdateGate(now + 4.0 * pd, gf);
			Assert::IsFalse(origRes.evaluated);
			Assert::AreEqual(0, origRes.level);
			Assert::IsFalse(p.SetOriginalPathway(false, now + 5.0 * pd));

			// Disconnected Presenter matches fresh legacy Presenter bit-for-bit across 500 frames.
			Presenter fresh;
			p.ResetGate();
			p.SyncOverloadState(false, true);
			std::mt19937 rng(182u);
			std::uniform_real_distribution<double> costDist(5.0, 35.0);
			double t = 100.0;
			for (int i = 0; i < 500; ++i, t += ps)
			{
				const double nf = costDist(rng), ex = costDist(rng) * 0.25, est = 1.5;
				fresh.newFrameCost.Add(t, nf);
				fresh.extraCostOwn.Add(t, ex);
				fresh.estimateCost.Add(t, est);
				p.newFrameCost.Add(t, nf);
				p.extraCostOwn.Add(t, ex);
				p.estimateCost.Add(t, est);
				gf.late = (i % 97 == 50);
				const PresenterGateResult rf = fresh.UpdateGate(t, gf);
				const PresenterGateResult rp = p.UpdateGate(t, gf);
				Assert::AreEqual(rf.level, rp.level);
				Assert::AreEqual(rf.evaluated, rp.evaluated);
				Assert::AreEqual(rf.probing, rp.probing);
				Assert::AreEqual(rf.change.changed, rp.change.changed);
				Assert::AreEqual(rf.change.from, rp.change.from);
				Assert::AreEqual(rf.change.to, rp.change.to);
				Assert::AreEqual(std::string(rf.change.why), std::string(rp.change.why));
				Assert::AreEqual(rf.input.costs.newFrameMs, rp.input.costs.newFrameMs);
				Assert::AreEqual(rf.input.costs.extraMs, rp.input.costs.extraMs);
			}
		}
	};

	// W4-2 / SK-PERF-RA / GEM-174 (verdict-V6 PERF-1, plan-CG-gemini-packages s4): cached nearest-rank P95 in CostWindow
	// with zero-pop Trim preservation, rejected-sample preservation, and redundant-sort elimination in Presenter::UpdateGate.
	TEST_CLASS(RenderAheadGateCostTests)
	{
	public:
		static double OracleNearestRankP95(const std::deque<std::pair<double, double>>& samples)
		{
			if (samples.empty()) return 0.0;
			std::vector<double> v;
			v.reserve(samples.size());
			for (const auto& s : samples) v.push_back(s.second);
			std::sort(v.begin(), v.end());
			const size_t c = static_cast<size_t>(std::ceil(0.95 * static_cast<double>(v.size())));
			const size_t k = c > 0 ? c - 1 : 0;
			return v[k < v.size() ? k : v.size() - 1];
		}

		// T1: deterministic fill 300 and kCapacity (2048) UpdateGate cost benchmark (non-timing assertions only).
		TEST_METHOD(UpdateGateCostBench)
		{
			const size_t fills[] = { 300u, CostWindow::kCapacity };
			for (size_t fill : fills)
			{
				// (fill - 0.5) intervals span 5.0 s strictly without landing on the exact s.first == now - 5.0 boundary.
				const double stepSec = CostWindow::kWindowSeconds / (static_cast<double>(fill) - 0.5);
				double runsNs[3] = {};
				for (int rep = 0; rep < 3; ++rep)
				{
					Presenter p;
					std::mt19937 rng(4200u + static_cast<unsigned>(fill) + static_cast<unsigned>(rep));
					std::uniform_real_distribution<double> nf(8.0, 22.0), ex(2.0, 6.0), est(0.5, 2.0);
					double now = 10.0;
					for (size_t i = 0; i < fill; ++i)
					{
						now += stepSec;
						p.newFrameCost.Add(now, nf(rng));
						p.extraCostOwn.Add(now, ex(rng));
						p.extraCostExternal.Add(now, ex(rng));
						p.estimateCost.Add(now, est(rng));
					}
					Assert::AreEqual(fill, p.newFrameCost.Count());
					Assert::AreEqual(fill, p.extraCostOwn.Count());
					Assert::AreEqual(fill, p.extraCostExternal.Count());
					Assert::AreEqual(fill, p.estimateCost.Count());

					PresenterGateFrame f;
					f.sourcePeriod = 1.0 / 24.0;
					f.displayPeriod = 1.0 / 60.0;
					f.l1Available = true;
					f.maxExtras = 2;

					size_t evaluatedCount = 0;
					const auto t0 = std::chrono::steady_clock::now();
					for (int call = 0; call < 20000; ++call)
					{
						now += stepSec;
						p.newFrameCost.Add(now, nf(rng));
						p.extraCostOwn.Add(now, ex(rng));
						p.extraCostExternal.Add(now, ex(rng));
						p.estimateCost.Add(now, est(rng));
						const PresenterGateResult r = p.UpdateGate(now, f);
						if (r.evaluated) ++evaluatedCount;
					}
					const auto t1 = std::chrono::steady_clock::now();
					runsNs[rep] = std::chrono::duration<double, std::nano>(t1 - t0).count() / 20000.0;

					Assert::AreEqual<size_t>(20000u, evaluatedCount);
					Assert::AreEqual(fill, p.newFrameCost.Count());
					Assert::AreEqual(fill, p.extraCostOwn.Count());
					Assert::AreEqual(fill, p.extraCostExternal.Count());
					Assert::AreEqual(fill, p.estimateCost.Count());
				}
				std::sort(runsNs, runsNs + 3);
				char msg[160] = {};
				std::snprintf(msg, sizeof(msg), "RA-GATE-BENCH fill=%zu ns_per_call=%.1f\n", fill, runsNs[1]);
				Logger::WriteMessage(msg);
			}
		}

		// T2a: bit-exact P95 parity vs fresh std::sort nearest-rank across 300 & 2048 fills + 20,000 seeded adversarial ops.
		TEST_METHOD(CachedP95EqualsAFreshNearestRankSort)
		{
			// Explicit fill=300 and fill=2048 (+ overflow past 2048) check.
			for (size_t targetFill : { size_t(300), CostWindow::kCapacity })
			{
				CostWindow w;
				std::deque<std::pair<double, double>> oracle;
				std::mt19937 fillRng(static_cast<unsigned>(targetFill));
				std::uniform_real_distribution<double> val(0.0, 50.0);
				const double dt = CostWindow::kWindowSeconds / static_cast<double>(targetFill + 64);
				double now = 1.0;
				for (size_t i = 0; i < targetFill + 32; ++i)
				{
					now += dt;
					const double ms = val(fillRng);
					w.Add(now, ms);
					oracle.emplace_back(now, ms);
					while (!oracle.empty() && oracle.front().first < now - CostWindow::kWindowSeconds)
						oracle.pop_front();
					while (oracle.size() > CostWindow::kCapacity)
						oracle.pop_front();
					Assert::AreEqual(oracle.size(), w.Count());
					Assert::AreEqual(OracleNearestRankP95(oracle), w.P95());
					Assert::AreEqual(OracleNearestRankP95(oracle), w.P95(), L"second P95() hits cache bit-exact");
				}
			}

			// 20,000 random ops: finite/NaN/+Inf/-Inf/negative Add, zero-pop & multi-pop Trim, >2048 overflow, Reset.
			CostWindow w;
			std::deque<std::pair<double, double>> oracle;
			std::mt19937 rng(20261127u);
			std::uniform_int_distribution<int> opDist(0, 99);
			std::uniform_real_distribution<double> msDist(0.0, 100.0);
			std::uniform_real_distribution<double> stepDist(0.0, 0.004);
			std::uniform_real_distribution<double> jumpDist(0.5, 6.0);

			double now = 0.0;
			double prevOracleP95 = 0.0;
			size_t oracleP95Changes = 0;
			size_t staleTrimCacheMismatches = 0;   // In-test negative control: cache that forgets to invalidate on Trim pop
			double staleTrimCached = 0.0;
			bool staleTrimValid = false;

			for (int step = 0; step < 20000; ++step)
			{
				const int op = opDist(rng);
				if (op < 65)
				{
					now += stepDist(rng);
					const double ms = msDist(rng);
					w.Add(now, ms);
					oracle.emplace_back(now, ms);
					while (!oracle.empty() && oracle.front().first < now - CostWindow::kWindowSeconds)
						oracle.pop_front();
					while (oracle.size() > CostWindow::kCapacity)
						oracle.pop_front();
					staleTrimValid = false;
				}
				else if (op < 77)
				{
					// Invalid samples: negative, NaN, +Inf, -Inf must be ignored without invalidating cache.
					const int kind = step % 4;
					const double bad = kind == 0 ? -1.25 :
						kind == 1 ? std::numeric_limits<double>::quiet_NaN() :
						kind == 2 ? std::numeric_limits<double>::infinity() :
						-std::numeric_limits<double>::infinity();
					w.Add(now, bad);
				}
				else if (op < 88)
				{
					// Zero-pop Trim (tiny advance or same timestamp).
					w.Trim(now);
				}
				else if (op < 98)
				{
					// Time jump expiring 0..N samples via Trim.
					now += jumpDist(rng);
					w.Trim(now);
					while (!oracle.empty() && oracle.front().first < now - CostWindow::kWindowSeconds)
						oracle.pop_front();
					// Note: staleTrimValid intentionally NOT cleared here to prove Trim-pop invalidation is non-vacuous!
				}
				else
				{
					w.Reset();
					oracle.clear();
					staleTrimValid = false;
				}

				const double expected = OracleNearestRankP95(oracle);
				if (expected != prevOracleP95)
				{
					++oracleP95Changes;
					prevOracleP95 = expected;
				}
				const double naiveGot = oracle.empty() ? 0.0 : (staleTrimValid ? staleTrimCached : (staleTrimValid = true, staleTrimCached = expected));
				if (naiveGot != expected)
					++staleTrimCacheMismatches;

				Assert::AreEqual(oracle.size(), w.Count());
				Assert::AreEqual(expected, w.P95());
				Assert::AreEqual(expected, w.P95());   // cached repeat read
			}
			Assert::IsTrue(oracleP95Changes >= 1000u, L"oracle P95 changed >= 1000 times across the trace");
			Assert::IsTrue(staleTrimCacheMismatches > 0u,
				L"Negative control: omitting Trim-pop cache invalidation diverges on the exact same trace");
		}

		// T2b: KnownCost::Trim and Current match independent legacy formula across minSamples=1 and minSamples=4, and forward QuantileEvaluations.
		TEST_METHOD(KnownCostTrimAndCurrentMatchTheLegacyFormula)
		{
			for (size_t minSamples : { size_t(1), size_t(4) })
			{
				KnownCost kc(minSamples);
				std::deque<std::pair<double, double>> oracle;
				double heldMs = 0.0, heldAt = 0.0;

				auto stepCheck = [&](double now)
				{
					kc.Trim(now);
					while (!oracle.empty() && oracle.front().first < now - CostWindow::kWindowSeconds)
						oracle.pop_front();
					const bool measured = oracle.size() >= minSamples && minSamples > 0;
					const double p95 = OracleNearestRankP95(oracle);
					if (measured)
					{
						heldMs = p95;
						heldAt = now;
					}
					else if (heldMs > 0.0 && now - heldAt > KnownCost::kHoldSeconds)
					{
						heldMs = 0.0;
					}
					const double expectedCurrent = measured ? p95 : heldMs;
					const bool expectedKnown = measured || heldMs > 0.0;
					Assert::AreEqual(oracle.size(), kc.Count());
					Assert::AreEqual(measured, kc.Measured());
					Assert::AreEqual(expectedKnown, kc.Known());
					Assert::AreEqual(expectedCurrent, kc.Current());
					Assert::AreEqual(p95, kc.P95());
				};

				stepCheck(0.0);
				const double vals[] = { 4.2, 9.5, 6.1, 12.8, 7.3, 15.0 };
				for (size_t i = 0; i < 6; ++i)
				{
					const double t = 1.0 + i * 0.2;
					kc.Add(t, vals[i]);
					oracle.emplace_back(t, vals[i]);
					const size_t before = kc.QuantileEvaluations();
					stepCheck(t);
					if (oracle.size() >= minSamples)
						Assert::AreEqual(before + 1u, kc.QuantileEvaluations(), L"Trim + Current + P95 share ONE quantile evaluation");
				}
				stepCheck(6.5);    // partial expiry (1.0, 1.2, 1.4 popped; 1.6, 1.8, 2.0 remain: 3 samples)
				stepCheck(8.0);    // empty window, held value active (< 30 s)
				Assert::IsTrue(kc.Known() && !kc.Measured());
				stepCheck(25.0);   // still within 30 s hold
				Assert::IsTrue(kc.Known());
				stepCheck(38.0);   // > 30 s past last measured (heldAt <= 6.5 s): hold expires to 0
				Assert::IsFalse(kc.Known());
				Assert::AreEqual(0.0, kc.Current());

				kc.Add(40.0, 8.0);
				oracle.emplace_back(40.0, 8.0);
				stepCheck(40.0);
				kc.Reset();
				oracle.clear();
				heldMs = heldAt = 0.0;
				Assert::AreEqual<size_t>(0u, kc.Count());
				Assert::IsFalse(kc.Known());
				Assert::AreEqual(0.0, kc.Current());
			}
		}

		// T2c: QuantileEvaluations proves zero-pop Trim & NaN/negative Add keep cache valid, pop invalidates, and UpdateGate runs 4 -> 0 -> 1 sorts (down from 7).
		TEST_METHOD(UpdateGateEvaluatesEachQuantileOncePerChange)
		{
			CostWindow w;
			Assert::AreEqual(0.0, w.P95());
			Assert::AreEqual<size_t>(0u, w.QuantileEvaluations(), L"empty window evaluates 0 quantiles");

			for (int i = 1; i <= 20; ++i)
				w.Add(1.0 + i * 0.01, static_cast<double>(i));
			Assert::AreEqual<size_t>(0u, w.QuantileEvaluations(), L"lazy until P95() is read");
			Assert::AreEqual(19.0, w.P95());
			Assert::AreEqual<size_t>(1u, w.QuantileEvaluations());
			Assert::AreEqual(19.0, w.P95());
			Assert::AreEqual<size_t>(1u, w.QuantileEvaluations(), L"cached read does not re-sort");

			// Zero-pop Trim preserves cache.
			w.Trim(2.0);
			Assert::AreEqual(19.0, w.P95());
			Assert::AreEqual<size_t>(1u, w.QuantileEvaluations(), L"zero-pop Trim must NOT invalidate cache");

			// Rejected negative / NaN / +-Inf Add preserves cache.
			w.Add(2.0, -0.001);
			w.Add(2.0, std::numeric_limits<double>::quiet_NaN());
			w.Add(2.0, std::numeric_limits<double>::infinity());
			w.Add(2.0, -std::numeric_limits<double>::infinity());
			Assert::AreEqual(19.0, w.P95());
			Assert::AreEqual<size_t>(1u, w.QuantileEvaluations(), L"rejected negative/NaN/Inf Add must NOT invalidate cache");

			// Negative control: advancing time so Trim pops >= 1 sample MUST invalidate and re-evaluate.
			w.Trim(1.0 + 0.055 + CostWindow::kWindowSeconds);   // pops first 5 samples (1..5), leaving 6..20 (15 samples -> ceil(14.25)=15 -> 20.0)
			Assert::AreEqual<size_t>(15u, w.Count());
			Assert::AreEqual(20.0, w.P95());
			Assert::AreEqual<size_t>(2u, w.QuantileEvaluations(), L"pop in Trim MUST invalidate cache and re-evaluate");

			// Capacity pop at kCapacity (2048) invalidates cache.
			CostWindow cap;
			for (size_t i = 0; i < CostWindow::kCapacity; ++i)
				cap.Add(10.0 + i * 0.001, static_cast<double>(i));
			const double p95BeforeOverflow = cap.P95();
			Assert::AreEqual<size_t>(1u, cap.QuantileEvaluations());
			cap.Add(10.0 + CostWindow::kCapacity * 0.001, 99999.0);   // pops oldest at capacity 2048
			Assert::AreEqual(CostWindow::kCapacity, cap.Count());
			Assert::IsTrue(cap.P95() > p95BeforeOverflow);
			Assert::AreEqual<size_t>(2u, cap.QuantileEvaluations(), L"capacity pop in Add MUST invalidate cache");

			// Reset clears cache without corrupting empty behavior.
			cap.Reset();
			Assert::AreEqual(0.0, cap.P95());
			Assert::AreEqual<size_t>(2u, cap.QuantileEvaluations());
			cap.Add(50.0, 11.5);
			Assert::AreEqual(11.5, cap.P95());
			Assert::AreEqual<size_t>(3u, cap.QuantileEvaluations());

			// Presenter::UpdateGate redundant-sort elimination (both legacy and arbiter-connected modes):
			for (bool arbiterMode : { false, true })
			{
				Presenter p;
				p.SyncOverloadState(arbiterMode, true);
				auto totalEvals = [&p]()
				{
					return p.newFrameCost.QuantileEvaluations() +
						p.extraCostOwn.QuantileEvaluations() +
						p.extraCostExternal.QuantileEvaluations() +
						p.estimateCost.QuantileEvaluations();
				};

				double now = 10.0;
				for (int i = 0; i < 12; ++i)
				{
					now += 1.0 / 60.0;
					p.newFrameCost.Add(now, 15.0 + i * 0.1);
					p.extraCostOwn.Add(now, 4.0 + i * 0.1);
					p.extraCostExternal.Add(now, 3.0 + i * 0.1);
					p.estimateCost.Add(now, 1.2 + i * 0.05);
				}

				PresenterGateFrame f;
				f.sourcePeriod = 1.0 / 24.0;
				f.displayPeriod = 1.0 / 60.0;
				f.l1Available = true;
				f.maxExtras = 2;

				// 1. All 4 windows dirty -> exactly 4 evaluations (pre-W4-2 ran 7: 3 in KnownCost::Trim + 4 in P95/Current!).
				const size_t e0 = totalEvals();
				p.UpdateGate(now, f);
				const size_t e1 = totalEvals();
				Assert::AreEqual<size_t>(4u, e1 - e0, L"1 fresh sample in each of 4 windows -> +4 evaluations (down from 7)");

				// 2. Second UpdateGate at same now (and small zero-pop advance) with 0 new samples -> +0 evaluations!
				p.UpdateGate(now, f);
				p.UpdateGate(now + 1.0 / 60.0, f);
				Assert::AreEqual(e1, totalEvals(), L"unchanged windows + zero-pop Trim -> +0 evaluations");

				// 3. Invalid NaN / negative samples across all 4 windows -> +0 evaluations!
				p.newFrameCost.Add(now, -2.0);
				p.extraCostOwn.Add(now, std::numeric_limits<double>::quiet_NaN());
				p.extraCostExternal.Add(now, -1.0);
				p.estimateCost.Add(now, std::numeric_limits<double>::quiet_NaN());
				p.UpdateGate(now + 2.0 / 60.0, f);
				Assert::AreEqual(e1, totalEvals(), L"rejected invalid samples -> +0 evaluations");

				// 4. Only newFrameCost receives 1 valid sample -> +1 evaluation!
				now += 3.0 / 60.0;
				p.newFrameCost.Add(now, 18.5);
				p.UpdateGate(now, f);
				Assert::AreEqual(e1 + 1u, totalEvals(), L"only newFrameCost changed -> +1 evaluation");
			}
		}
	};

	// P1 ra-td-epoch (115 OUTPUT 22; p6-4 retro gate F2; conformance C25): the gate's epoch keys on
	// render_ahead OR temporal detail, and the TD key is its mode AND its look-ahead depth. Any change
	// of either starts the gate again; TD off is key 0, the epoch's initial key, so TD off changes nothing.
	TEST_CLASS(PresenterTdEpochTests)
	{
	public:
		// The TD look-ahead depth at full strength (core/DelayBudget.h); never a new literal.
		static constexpr int kTdDepth = DelayBudget::kDesignDepth;

		static TdEpochState Td(TdEpochMode mode, int aheadFrames)
		{
			TdEpochState s;
			s.mode = mode;
			s.aheadFrames = aheadFrames;
			return s;
		}

		TEST_METHOD(TdEpochKeyIsZeroWhenOffWhateverTheDepth)
		{
			Assert::AreEqual<uint32_t>(0u, TdEpochState{}.Key(), L"a default state is TD off");
			const int depths[] = { 0, kTdDepth - 1, kTdDepth, kTdDepth + 2 };
			for (const int d : depths)
				Assert::AreEqual<uint32_t>(0u, Td(TdEpochMode::Off, d).Key(), L"TD off: key 0 whatever the depth");

			const uint32_t shadow = Td(TdEpochMode::Shadow, kTdDepth).Key();
			const uint32_t on = Td(TdEpochMode::On, kTdDepth).Key();
			const uint32_t onShallower = Td(TdEpochMode::On, kTdDepth - 1).Key();
			Assert::AreNotEqual<uint32_t>(0u, shadow, L"shadow is not off");
			Assert::AreNotEqual<uint32_t>(0u, on, L"on is not off");
			Assert::AreNotEqual<uint32_t>(shadow, on, L"the mode is in the key");
			Assert::AreNotEqual<uint32_t>(on, onShallower, L"the depth is in the key");
			Assert::AreNotEqual<uint32_t>(0u, Td(TdEpochMode::On, 0).Key(), L"on with no look-ahead is still on");
			// Negative control: the same depth with the mode changed is a different key.
			Assert::AreNotEqual(Td(TdEpochMode::Off, kTdDepth).Key(), shadow, L"Shadow 4 != Off 4");

			// The depth is clamped to 0..255 (spec Scope 1): out-of-range depths alias the bounds, never wrap.
			Assert::AreEqual(Td(TdEpochMode::On, 0).Key(), Td(TdEpochMode::On, -1).Key(), L"below 0 clamps to 0");
			Assert::AreEqual(Td(TdEpochMode::On, 255).Key(), Td(TdEpochMode::On, 256).Key(), L"above 255 clamps to 255");
			Assert::AreNotEqual(Td(TdEpochMode::On, 0).Key(), Td(TdEpochMode::On, 256).Key(), L"256 does not wrap to 0");
			// Pure: the same state gives the same key.
			Assert::AreEqual(on, Td(TdEpochMode::On, kTdDepth).Key());
		}

		// One TD settings step: SetTemporalDetail reports a new key exactly when the epoch restarts.
		static void Step(Presenter& p, const TdEpochState& s, bool expectNew, const wchar_t* what)
		{
			Assert::AreEqual(expectNew, p.SetTemporalDetail(s), what);
			Assert::AreEqual(s.Key(), p.temporalDetail.Key(), L"the Presenter keeps the state it was given");
			Assert::AreEqual(expectNew, p.epoch.Changed(5, 2.5), what);
			Assert::IsFalse(p.epoch.Changed(5, 2.5), L"and the new epoch is settled after one frame");
		}

		TEST_METHOD(ATdModeOrDepthChangeStartsANewGateEpoch)
		{
			for (int renderAhead = 0; renderAhead < 2; ++renderAhead)
			{
				Presenter p;
				if (renderAhead != 0)
					Assert::IsTrue(p.ActivatesOn(false, true), L"render_ahead switched on first");
				Assert::IsTrue(p.epoch.Changed(5, 2.5), L"the first frame starts the epoch");
				Assert::IsFalse(p.epoch.Changed(5, 2.5), L"settled");

				// Control: TD off at another depth is still key 0, no new epoch (the key, not the call, resets).
				Step(p, Td(TdEpochMode::Off, kTdDepth + 2), false, L"off -> off at another depth: no reset");
				Step(p, Td(TdEpochMode::On, kTdDepth), true, L"off -> on: a new epoch");
				Step(p, Td(TdEpochMode::On, kTdDepth), false, L"the same state again: no reset");
				Step(p, Td(TdEpochMode::Shadow, kTdDepth), true, L"on -> shadow: a new epoch");
				Step(p, Td(TdEpochMode::On, kTdDepth), true, L"shadow -> on: a new epoch");
				Step(p, Td(TdEpochMode::On, kTdDepth - 1), true, L"on, depth 4 -> 3: a new epoch");
				Step(p, Td(TdEpochMode::Off, kTdDepth - 1), true, L"-> off: a new epoch");
				Step(p, Td(TdEpochMode::Off, 0), false, L"off stays off: no reset");

				// Separation: the epoch key does not activate the Presenter (TD's render wiring does, later).
				Step(p, Td(TdEpochMode::On, kTdDepth), true, L"on again");
				Assert::IsFalse(p.tdOn, L"SetTemporalDetail leaves tdOn alone");
				Assert::IsFalse(p.Active(false), L"TD keyed on without render_ahead: the Presenter stays off");
				Assert::AreEqual(renderAhead != 0, p.Active(renderAhead != 0), L"Active is still render_ahead alone");
			}
		}

		TEST_METHOD(TdOffLeavesTheEpochSequenceBitIdentical)
		{
			// A random walk over the epoch's inputs. The seed is arbitrary (any seed must pass: the
			// claim is exact identity). Cadences are exact ratios with no jitter, so after a reset both
			// epochs hold the same reference ratio and the negative control can differ at one step only.
			struct Op
			{
				uint64_t generation;
				double cadence;
				bool invalidate;
				int depth;
			};
			std::mt19937 rng(0x7D0E9u);
			std::uniform_int_distribution<int> pick(0, 99);
			const double cadences[] = { 60.0 / 24.0, 60.0 / 30.0, 60.0 / 60.0, 120.0 / 24.0 };
			std::vector<Op> ops;
			uint64_t generation = 1;
			int cadence = 0;
			for (int i = 0; i < 2000; ++i)
			{
				if (pick(rng) < 3)
					++generation;
				if (pick(rng) < 3)
					cadence = pick(rng) % 4;
				const bool invalidate = pick(rng) < 2;
				ops.push_back({ generation, cadences[cadence], invalidate, pick(rng) % (kTdDepth + 3) });
			}

			// viaPresenter false: a plain GateEpoch; true: Presenter.epoch with TD off, shadow from step injectAt on.
			const auto run = [&ops](bool viaPresenter, size_t injectAt) {
				GateEpoch plain;
				Presenter p;
				std::vector<bool> seq;
				for (size_t i = 0; i < ops.size(); ++i)
				{
					const Op& op = ops[i];
					GateEpoch& e = viaPresenter ? p.epoch : plain;
					if (viaPresenter)
					{
						const bool shadow = i >= injectAt;
						const TdEpochState s = shadow ? Td(TdEpochMode::Shadow, kTdDepth) : Td(TdEpochMode::Off, op.depth);
						Assert::AreEqual(i == injectAt, p.SetTemporalDetail(s), L"only the switch to shadow is a new key");
					}
					if (op.invalidate)
						e.Invalidate();
					seq.push_back(e.Changed(op.generation, op.cadence));
				}
				return seq;
			};
			const size_t never = ops.size();
			const std::vector<bool> plain = run(false, never);
			const std::vector<bool> tdOff = run(true, never);
			Assert::IsTrue(plain == tdOff, L"TD off at any depth: the same Changed() sequence as a plain GateEpoch");

			// The walk is not trivial: both new epochs and settled frames occur.
			const auto resets = std::count(plain.begin(), plain.end(), true);
			Assert::IsTrue(resets > 1 && static_cast<size_t>(resets) < plain.size(), L"the walk exercises both answers");

			// Negative control: switch to shadow at the first settled frame from the middle on.
			size_t k = plain.size() / 2;
			while (k < plain.size() && plain[k])
				++k;
			Assert::IsTrue(k < plain.size(), L"a settled frame exists after the middle");
			const std::vector<bool> injected = run(true, k);
			std::vector<size_t> differ;
			for (size_t i = 0; i < plain.size(); ++i)
				if (plain[i] != injected[i])
					differ.push_back(i);
			Assert::AreEqual<size_t>(1u, differ.size(), L"TD shadow differs at exactly one step");
			Assert::AreEqual(k, differ.front(), L"the step where TD switched");
			Assert::IsTrue(injected[k], L"there, a new epoch");
		}

		TEST_METHOD(TdEpochStateForMapsTheTemporalDetailSetting)
		{
			// Only the exact setting values "shadow" and "on" key TD; anything else is off.
			const char* offValues[] = { "off", "", "steady", "ON", "Shadow", " on" };
			for (const char* v : offValues)
			{
				const TdEpochState s = TdEpochStateFor(v);
				Assert::IsTrue(s.mode == TdEpochMode::Off, L"not a TD value: off");
				Assert::AreEqual(0, s.aheadFrames, L"off: no look-ahead");
				Assert::AreEqual<uint32_t>(0u, s.Key(), L"off: key 0");
			}
			const TdEpochState shadow = TdEpochStateFor("shadow");
			Assert::IsTrue(shadow.mode == TdEpochMode::Shadow);
			Assert::AreEqual(kTdDepth, shadow.aheadFrames, L"shadow looks ahead the design depth");
			const TdEpochState on = TdEpochStateFor("on");
			Assert::IsTrue(on.mode == TdEpochMode::On);
			Assert::AreEqual(kTdDepth, on.aheadFrames, L"on looks ahead the design depth");
			Assert::AreNotEqual(shadow.Key(), on.Key());

			// TD's default setting value is "off" (VpvRendererFields.h temporalDetail). The settings struct is not
			// included here: RendererSettingsExtension pulls libplacebo and the repair/scaling headers into this
			// CPU-only TU, so the default's string is mapped directly.
			Assert::AreEqual<uint32_t>(0u, TdEpochStateFor(std::string("off")).Key(), L"TD off by default: key 0");
		}
	};
}
