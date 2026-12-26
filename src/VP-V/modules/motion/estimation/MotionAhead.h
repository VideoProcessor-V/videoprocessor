// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstddef>
#include <cstdint>

#include <VP-V/core/lib/GeneralRate.h>
#include <VP-V/core/lib/GeneralRateLog.h>
#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/RateBounds.h>
#include <VP-V/modules/motion/estimation/MotionAheadDefaults.h>

// How far ahead the optical-flow engine works (docs/VP-nvof-ahead.md; owner
// 2026-10-16: "by default accumulate the optical flow vectors to 4 frame max
// depth. Low latency disables. Would ensure baseline queue defaults allow for
// at least a 4 frame lookahead and adjusts when set lower").
//
// The depth used for each frame is the configured depth (motion_ahead_frames,
// 0..4, default 4), off in low latency or without the engine, and never more
// than the source frames actually queued after the current one - a shallower
// queue means fewer pairs ahead, never waiting or added latency. Whatever is
// not computed ahead is computed by the matcher as today.
// B1 (2026-11-10): the frames really computed ahead are the LEAD (LeadFor below): every frame
// queued ahead, at least the depth, at most kMaxLead. motion_ahead_frames is now the minimum
// (queue floor + engage threshold; 0 = off); it no longer bounds the lead.
namespace MotionAhead
{
	// Single canonical definition of the P1 look-ahead gate outcome (B4 L1).
	enum class P1GateAction : unsigned char { SubmitClean, Defer, SkipBypass, SubmitDecodedInPlace };
	// kMaxDepth / kDefaultDepth / kMaxGeneralDepth live in MotionAheadDefaults.h.
	// r6 fix 3 (2026-10-24, look-ahead inventory item 41): the depth is a TIME at every rate. The
	// configured depth is frames at the 60 Hz reference (4 = 66.7 ms); a source rate turns it into
	// whole frames covering at least that time, at least one: 23.976/24/25/30p 2, 50p 4, 59.94/60p 4,
	// 120p 8, 240p 16 (kMaxGeneralDepth). Before, 24p held 4 (167 ms) and pushed the queue past the
	// 200 ms budget. An unmeasured rate keeps the configured frames, and general_rate_fixes off the
	// legacy count; either way the queue bounds what is really used (Decide: ShallowQueue).
	inline double AheadMs(int configured)
	{
		return static_cast<double>((std::max)(0, (std::min)(kMaxDepth, configured))) * 1000.0 / GeneralRate::kFrameCountReferenceHz;
	}
	inline int DepthAt(int configured, double sourceHz, bool general = true)
	{
		const int base = (std::max)(0, (std::min)(kMaxDepth, configured));
		if (base == 0)
			return 0;
		if (!general || !GeneralRate::Measured(sourceHz))
			return base;
		const double exact = AheadMs(base) * sourceHz / 1000.0;
		const double timed = std::ceil(exact * (1.0 - GeneralRate::kRateTolerance));
		return static_cast<int>((std::max)(1.0, (std::min)(static_cast<double>(kMaxGeneralDepth), timed)));
	}

	enum class Reason
	{
		Active,         // the configured depth, fully queued
		ShallowQueue,   // fewer frames queued than configured: what is there
		NoFramesAhead,  // nothing queued after the current frame
		Off,            // motion_ahead_frames: 0
		Disabled,       // optical_flow: off (the matcher only)
		LowLatency,     // a low-latency profile
		NoEngine,       // no optical-flow engine (not NVIDIA, failed self-check, not built yet)
		NoConsumer,     // neither the de-judder nor the interpolator estimates for this source (idle)
		// Batch B fold: BackwardPairs (low latency, no frame ahead: backward pairs on arrival) is retired with the backward pairs
		// (competitive low latency is motion-free, VectorDemand::DecideForHost); it was the last value, so no index moved.
	};

	struct Decision
	{
		int configured = kDefaultDepth;
		int available = 0;
		int depth = 0;
		Reason reason = Reason::NoEngine;
	};

	// `opticalFlow`: the optical_flow setting (owner 2026-10-16: the engine is the
	// established default; optical_flow: off disables it).
	// consumer: a motion estimate would run for this source (the de-judder or the interpolator:
	// DejudderPolicy Active / NoNextFrame / NextFrameDiffers). Without one no frames are submitted
	// (intent audit 2026-10-16: pairs were computed for 60p after film); the producer stays alive, idle.
	inline Decision Decide(int configured, bool lowLatency, bool engineAvailable, size_t availableFutureFrames, bool opticalFlow = true,
		bool consumer = true)
	{
		Decision d;
		// `configured`: DepthAt(motion_ahead_frames, rate) - motion_ahead_frames itself at 60 Hz and below.
		d.configured = (std::max)(0, (std::min)(kMaxGeneralDepth, configured));
		d.available = static_cast<int>((std::min)(availableFutureFrames, static_cast<size_t>(1000)));
		if (!opticalFlow) d.reason = Reason::Disabled;
		else if (d.configured == 0) d.reason = Reason::Off;
		else if (lowLatency) d.reason = Reason::LowLatency;
		else if (!consumer) d.reason = Reason::NoConsumer;
		else if (!engineAvailable) d.reason = Reason::NoEngine;
		else if (d.available == 0) d.reason = Reason::NoFramesAhead;
		else
		{
			d.depth = (std::min)(d.configured, d.available);
			d.reason = d.depth < d.configured ? Reason::ShallowQueue : Reason::Active;
		}
		return d;
	}

	inline const char* Describe(Reason reason)
	{
		switch (reason)
		{
		case Reason::Active: return "active";
		case Reason::ShallowQueue: return "fewer frames queued than configured";
		case Reason::NoFramesAhead: return "no frames queued ahead";
		case Reason::Off: return "off (motion_ahead_frames 0)";
		case Reason::Disabled: return "off (optical_flow off: the matcher runs)";
		case Reason::LowLatency: return "off in low latency";
		case Reason::NoEngine: return "no optical-flow engine (the matcher runs)";
		case Reason::NoConsumer: return "idle (no motion estimate runs for this source)";
		}
		return "?";
	}

	// B1 (owner 2026-11-10; doc 91 C "Precompute lane runs the FULL queue depth, tied dynamically"): the LEAD, the frames the walk
	// actually hands the producer ahead of the render, is every frame queued after the current one, whatever made the queue that deep
	// (queue mode By frames or By time; the queue target is not changed here). The measurement is the render loop's one count of the
	// non-repeat frames queued after the current one (window.availableFutureFrames -> queuedFutureFrames, the same count Decide's
	// `available` reads); no second measurement. `depth` (Decide, DepthAt of motion_ahead_frames) keeps its meaning and every reader
	// of it (the queue floor m_queueTargetFloor / LockedFilmQueueTarget, the engage threshold, the no-pair tracker) is unchanged: it is
	// the MINIMUM the queue is kept deep enough for, never the source of the lead. Reading the lead there instead would feed the queue
	// size back into its own floor (a ratchet: the queue could never shrink).
	// The structural bound: the P2 slot ring holds kP2RingPairs pairs (VectorEngineState::p2Slot and the standalone Producer::slot
	// are built with it) and keeps kPairsKeptBehind of them for frames already at the render (the current pair (N-1, N) and the two
	// Prune keeps behind it: VectorEngineState::PruneBehindRender(renderSeq), i.e. Prune(renderSeq - 2)); a lead above the rest would evict the pairs of the next frames
	// to show before they are read (NVOF work thrown away, a matcher run instead). kRingMaxLead 13. Unchanged.
	constexpr int kP2RingPairs = 16;
	constexpr int kPairsKeptBehind = 3;
	constexpr int kRingMaxLead = kP2RingPairs - kPairsKeptBehind;
	// F34 M1: maximum declared back-retention that still fits kAheadCeiling ahead pairs inside the 16-pair P2 ring (16 - 6 = 10).
	constexpr int kMaxPairsKeptBehind = kP2RingPairs - int(VpSkeleton::kAheadCeiling);
	static_assert(kMaxPairsKeptBehind >= kPairsKeptBehind && kMaxPairsKeptBehind + int(VpSkeleton::kAheadCeiling) == kP2RingPairs,
		"10 back + 6 ahead must exactly fit the 16-pair P2 ring");
	// The cap (BEHAVIOUR-CHANGE OD-11-14-AHEAD-CAP, owner question window 2026-11-14; lead10/design-queue-keyed-products.md s10): the
	// look-ahead computes at most the ahead-compute ceiling, core/AheadCeiling.h kAheadCeiling 6, ahead of the render. BEFORE it was
	// kRingMaxLead 13 (every queued frame up to the ring; 217 ms at 60p). The frames further down the queue get their pairs as they
	// come within the lead (computed once, on approach). The queue length is not changed by it (the lane lead L still counts every
	// queued frame); the ring keeps its size. 6 = 100 ms at 60p, 250 ms at 24p.
	constexpr int kMaxLead = int(VpSkeleton::kAheadCeiling);
	static_assert(kMaxLead >= 1 && kMaxLead <= kRingMaxLead, "the ahead-compute ceiling fits the P2 ring (else raise the ring, never evict)");
	// The lead for a frame: 0 while the look-ahead is not running (depth 0: off, low latency, no engine, nothing queued; the walk then
	// hands the producer no frame), else the queued frames ahead, never below the depth, and never above kMaxLead
	// (also when the depth is larger: 120p's time-based depth 8 and 240p's 16 are held to the ceiling). Where the queue held exactly the
	// depth (60p with 4 queued ahead) the lead is the depth: the old behaviour.
	// IN-07: optional declaredNeed caps look-ahead strictly to what active consumers declared (0 = legacy full lead).
	inline int LeadFor(int depth, size_t queuedAhead, int declaredNeed = 0)
	{
		if (depth <= 0)
			return 0;
		const int ceiling = (declaredNeed > 0) ? (std::min)(kMaxLead, declaredNeed) : kMaxLead;
		const int queued = static_cast<int>((std::min)(queuedAhead, static_cast<size_t>(ceiling)));
		return (std::min)(ceiling, (std::max)(depth, queued));
	}
	// refs/109 F1 (AUDIT-R, owner accepted 2026-11-11): the cap BINDS when the look-ahead runs and either the queue holds more frames
	// ahead than kMaxLead (60p with the standard 250 ms queue: 14-15 ahead, lead 6) or the depth itself is above it (120p's 8, 240p's 16).
	// It was log-only (the "Motion ahead:" line, whose re-log key leaves the lead out); it is now visible (no silent fallbacks):
	// the vector engine status line while it binds SUSTAINED (LeadCapTracker); the fallback entry only as LeadShortOfDepth below.
	// R3 (lead 12, on OD 11-14): the lead held at the ceiling while MORE are queued is the DESIGNED state (the owner's 6), not a
	// downgrade: it is the Ctrl+I info line only (VectorDemand::StatusLine), no fallback entry. LeadCapped says it binds at all.
	inline bool LeadCapped(int depth, size_t queuedAhead)
	{
		return depth > 0 && (depth > kMaxLead || queuedAhead > static_cast<size_t>(kMaxLead));
	}
	// The consumer gets LESS than it asked: its declared depth (motion_ahead_frames at the rate, DepthAt: 120p's 8, 240p's 16) is above
	// the ceiling. Only this is the visible "motion_lookahead_capped" entry (no silent fallbacks), while it holds sustained.
	inline bool LeadShortOfDepth(int depth)
	{
		return depth > kMaxLead;
	}
	// MOA-8: the sustain thresholds as TIMES. Each was a frame count tuned at 60 Hz; no design rate is stated in the comments or the
	// 115 register, so the reference is that 60 Hz: 48 frames = 0.8 s (the producer made no pair), 24 frames = 0.4 s (a global-pair
	// run, the lead-cap run). A threshold is its seconds at the MEASURED source period, rounded to whole frames, at least 1:
	//   frames = round(referenceFrames * kSustainReferencePeriodMs / periodMs)
	// which is exactly referenceFrames at the 60 Hz period, 40 / 20 at 50 Hz, 19 / 10 at 24 Hz (0.8 s / 0.4 s each, within one frame).
	// An unknown period (<= 0 or not finite) keeps the reference counts, shown: GeneralRate::NoteFallback ("motion sustain thresholds",
	// the 60 Hz reference; the "rate assumed" fallback entry) until a measured period clears it.
	constexpr double kSustainReferencePeriodMs = 1000.0 / 60.0;
	constexpr unsigned kProducerSkipReferenceFrames = 48;   // 0.8 s at 60 Hz: submitted with no pair made
	constexpr unsigned kGlobalPairRunReferenceFrames = 24;  // GENERAL-REF: 0.4 s at 60 Hz reference, scaled by measured periodMs in SustainFramesFor
	constexpr unsigned kLeadCapReferenceFrames = 24;        // GENERAL-REF: 0.4 s at 60 Hz reference, scaled by measured periodMs in SustainFramesFor
	constexpr const char* kSustainFallbackSite = "motion sustain thresholds";
	inline GeneralRate::FallbackNotice& SustainFallbackNotice()
	{
		static GeneralRate::FallbackNotice notice;
		return notice;
	}
	inline void ClearSustainRateFallback()
	{
		SustainFallbackNotice().Use(true);
		GeneralRate::MarkMeasured(kSustainFallbackSite);
	}
	inline unsigned SustainFramesUnreported(unsigned referenceFrames, double periodMs)
	{
		const bool measured = periodMs > 0.0 && std::isfinite(periodMs);
		if (!measured)
			return referenceFrames;
		const double frames = std::floor(static_cast<double>(referenceFrames) * kSustainReferencePeriodMs / periodMs + 0.5);
		const double maxFrames = static_cast<double>((std::numeric_limits<unsigned>::max)());
		if (!std::isfinite(frames) || frames >= maxFrames)
			return (std::numeric_limits<unsigned>::max)();
		return frames < 1.0 ? 1u : static_cast<unsigned>(frames);
	}
	inline unsigned SustainFramesFor(unsigned referenceFrames, double periodMs)
	{
		const bool measured = periodMs > 0.0 && std::isfinite(periodMs);
		// GENERAL-REF: measured-rate fallback reported via GeneralRate::NoteFallback (the 60 Hz reference)
		GeneralRate::NoteFallback(SustainFallbackNotice(), measured, kSustainFallbackSite, 1000.0 / kSustainReferencePeriodMs);
		return SustainFramesUnreported(referenceFrames, periodMs);
	}
	inline unsigned ProducerSkipSustainFrames(double periodMs) { return SustainFramesFor(kProducerSkipReferenceFrames, periodMs); }
	inline unsigned GlobalPairRunFrames(double periodMs) { return SustainFramesFor(kGlobalPairRunReferenceFrames, periodMs); }
	inline unsigned LeadCapRunFrames(double periodMs) { return SustainFramesFor(kLeadCapReferenceFrames, periodMs); }

	// Sweep 2C (SW2C-18): quarter of one valid capture frame period in microseconds, bounded by DelayBudget::kProcessingAllowanceMs
	// so post-0-fps-pause sub-10-Hz measured rates never spin-stall the render thread for seconds or overflow int64_t.
	inline int64_t ShallowAheadP1WaitBudgetUs(double rateHz) noexcept
	{
		const double validFrameMs = CaptureRateBounds::Accepts(rateHz)
			? (1000.0 / rateHz)
			: kSustainReferencePeriodMs;
		const double quarterFrameUs = validFrameMs * 250.0;
		const double maxAllowanceUs = DelayBudget::kProcessingAllowanceMs * 1000.0;
		const double boundedUs = quarterFrameUs < 0.0
			? 0.0
			: (quarterFrameUs < maxAllowanceUs ? quarterFrameUs : maxAllowanceUs);
		return static_cast<int64_t>(boundedUs);
	}

	// The queue level swings by a frame as frames arrive and are shown: the visible state changes only after kLeadCapRun frames in a
	// row either way (the same 24-frame run as the global-pair miss, VectorEngine::NoteGlobalPair). Render thread.
	struct LeadCapTracker
	{
		static constexpr unsigned kLeadCapRun = kLeadCapReferenceFrames;   // the reference count (60 Hz); Note takes the run at the measured rate
		bool sustained = false;
		unsigned boundRun = 0;
		unsigned freeRun = 0;
		void Note(bool binds, unsigned run = kLeadCapRun)
		{
			if (binds) {
				++boundRun;
				freeRun = 0;
				if (boundRun >= run) sustained = true;
			}
			else {
				++freeRun;
				boundRun = 0;
				if (freeRun >= run) sustained = false;
			}
		}
	};

	// R3 (audit S5): the cap's two views composed, noted once per frame by PlanProducer and read by UpdateVectorEngine: the INFO
	// text (the ceiling binds sustained: the designed state) and the fallback ENTRY (the depth asks more than the ceiling, sustained),
	// with the depth asked for the entry's words. Both only while the forward look-ahead runs. Render thread.
	struct LeadCapState
	{
		LeadCapTracker atCeiling;      // LeadCapped: binds at all
		LeadCapTracker shortOfDepth;   // LeadShortOfDepth: the consumer gets less than it asks
		int asked = 0;                 // the last depth above the ceiling
		void Note(int depth, size_t queuedAhead, unsigned run = LeadCapTracker::kLeadCapRun)
		{
			atCeiling.Note(LeadCapped(depth, queuedAhead), run);
			shortOfDepth.Note(LeadShortOfDepth(depth), run);
			if (LeadShortOfDepth(depth))
				asked = depth;
		}
		bool InfoShown(bool forward) const { return forward && atCeiling.sustained; }
		bool EntryShown(bool forward) const { return forward && shortOfDepth.sustained; }
	};

	// The queue (current frame plus the frames after it) that holds `depth` ahead.
	inline size_t QueueFramesFor(int depth) { return static_cast<size_t>((std::max)(0, depth)) + 1; }
	// The producer's pending submissions before the oldest is dropped: 6 at the default depth
	// (unchanged), the depth plus the current frame plus one above it. B1: the producer sizes it for
	// the larger of the depth and the lead (Producer::SetDepth / SetLead), so a walk that hands it the
	// whole queue at an engage (up to lead + 1 frames in one pass) drops nothing.
	inline size_t PendingJobsFor(int depth) { return (std::max)(size_t{ 6 }, QueueFramesFor(depth) + 1); }

	// Slice 16 D1 (refs/105 s3.4): per-job deadline from the MEASURED source frame period and the capped lead
	// (always clamped to kMaxLead, never kRingMaxLead). Unknown period (<= 0 or non-finite) returns a zero
	// time_point meaning "no deadline -> never skip".
	inline double DeadlineBudgetMs(int lead, double periodMs)
	{
		if (!(periodMs > 0.0) || !std::isfinite(periodMs))
			return 0.0;
		const int cappedLead = (std::max)(1, (std::min)(kMaxLead, lead)); // VPV-FALLBACK motion_lookahead_capped: lead cap reported via FallbackCatalog::MotionLookaheadCapped
		return static_cast<double>(cappedLead) * periodMs;
	}

	template <class TimePoint>
	inline TimePoint DeadlineFor(TimePoint submit, int lead, double periodMs)
	{
		const double budgetMs = DeadlineBudgetMs(lead, periodMs);
		if (!(budgetMs > 0.0))
			return TimePoint{};
		const auto delta = std::chrono::duration_cast<typename TimePoint::duration>(
			std::chrono::duration<double, std::milli>(budgetMs));
		return submit + delta;
	}

	// MOA-6: the lead a job's deadline is budgeted with. `framesAhead` is the frame's own place in the queue: 0 = on screen now,
	// 1 = the next frame to be shown, k = shown k periods from now; kFramesAheadUnknown (-1) = not known: the lead alone, as before.
	// A frame is never given more than the periods before its own display, so at an engage (the whole queue submitted in one pass)
	// the front frames are skipped as late instead of computed after they were shown. At steady state the one new frame sits at the
	// queue's back (framesAhead >= lead): the result is the lead itself, bit-equal to the former deadline.
	constexpr int kFramesAheadUnknown = -1;
	inline int DeadlineLeadFor(int lead, int framesAhead)
	{
		return framesAhead >= 0 && framesAhead < lead ? framesAhead : lead;
	}
	// The deadline of a job submitted at `submit`: framesAhead periods after it, the lead cap and an unknown period as DeadlineFor.
	// A frame on screen now (0) is due at the submit itself, so it is skipped as late as soon as any time has passed.
	template <class TimePoint>
	inline TimePoint DeadlineForFrame(TimePoint submit, int lead, int framesAhead, double periodMs)
	{
		if (framesAhead == 0 && periodMs > 0.0 && std::isfinite(periodMs))
			return submit;
		return DeadlineFor(submit, DeadlineLeadFor(lead, framesAhead), periodMs);
	}

	template <class TimePoint>
	inline bool PastDeadline(TimePoint now, TimePoint deadline)
	{
		return deadline.time_since_epoch().count() != 0 && now > deadline;
	}
}
