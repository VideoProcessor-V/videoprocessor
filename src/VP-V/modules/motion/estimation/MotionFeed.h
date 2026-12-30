// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Part D1 (DESIGN-4K-FEED.md section A, order step 2): MotionFeed — the ONE caller of
// MotionAhead::Producer::Submit for look-ahead frames. Hands frames over immediately when P1 is
// published on the lane processor thread (never waiting for the render loop), while keeping the
// slot as the truth (the skeleton "published" signal is only a wake-up).
//
// Lock order (fixed, unbreakable):
//   Bill queue lock -> MotionFeed::mutex_ -> MotionAhead::Producer lock
//   - MotionFeed NEVER takes Bill's queue lock or any lane lock.
//   - Frame keep-alives (SourceBuffer / VpvAnalysisLumaSource) are ALWAYS released strictly AFTER
//     MotionFeed::mutex_ is unlocked.
//   - Nobody waits inside MotionFeed (Producer::Submit takes its mutex briefly and never blocks).
//
// Shutdown / producer restart order (DESIGN-4K-FEED.md section A):
//   1. Unsubscribe from skeleton "published" signal and wait for any call in progress (DetachSignal)
//   2. Close feed, empty list, release all held frame buffers outside feed lock (Close)
//   3. Stop producer (Producer::Stop)
//   4. Stop lane threads

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/Products.h>
#include <VP-V/host/RendererExtension.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace MotionAhead
{
	// Shared break rule extracted from MotionAheadWalk.h:533-560 (DESIGN-4K-FEED.md order step 2.2),
	// used once inside MotionFeed::Pump.
	inline bool ComputeMotionAheadBreakBefore(
		bool gapBefore,
		bool filmUpdate,
		bool timingContinuityFixes,
		double rateHz,
		bool dolbyVisionTunnel,
		bool havePrev,
		const DejudderPolicy::MotionAheadFrame& prevFrame,
		const DejudderPolicy::MotionAheadFrame& curFrame,
		bool motionHistoryFixes)
	{
		return DejudderPolicy::MotionAheadBreakBefore(
			gapBefore,
			filmUpdate,
			timingContinuityFixes,
			rateHz,
			dolbyVisionTunnel,
			havePrev,
			prevFrame,
			curFrame,
			motionHistoryFixes);
	}

	class MotionFeed : public std::enable_shared_from_this<MotionFeed>
	{
	public:
		enum class OfferState : uint8_t { None = 0, Offering = 1, Offered = 2 };
		struct Entry
		{
			uint64_t seq = 0;
			uint64_t generation = 0;
			VpvAnalysisLumaSource source;
			std::shared_ptr<const void> frameKeepAlive;   // released strictly OUTSIDE mutex_
			DejudderPolicy::MotionAheadFrame aheadFrame;
			double rateHz = 0.0;
			bool gapBefore = false;
			bool forceBreakBefore = false;
			bool queueGapBarrier = false;   // set by OnQueueEvent(Gap); never cleared by OnArrival dedup
			uint64_t queueGapSeq = 0;       // gap frame seq this entry waits for (cleared once lastTakenSeq_ >= queueGapSeq)
			bool steadySubRateGap = false;
			bool filmUpdate = false;
			bool pendingEpochBoundary = false;
			bool sourceDiscontinuity = false;
			bool dolbyVisionTunnel = false;
			bool nativePlanarUnconverted = false;
			bool waitedForP1 = false;
			OfferState offerState = OfferState::None;
			uint64_t offerId = 0;
			int64_t arrivedQpc = 0;
			int64_t p1PublishedQpc = 0;
		};

		struct Config
		{
			uint64_t generation = 0;
			size_t queuedAhead = 0;
			size_t queueCapacity = 16;
			int configuredDepth = 2;
			int activeDepth = 2;
			int queueAheadCapacity = -1;
			VpSkeleton::Admission::LatencyMode latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
			bool vectorDemandEnabled = true;
			bool lowLatencyAllowed = false;
			bool timingContinuityFixes = true;
			bool motionHistoryFixes = true;
			bool sourceCodingFixes = true;
		};

		struct Stats
		{
			uint64_t handedOver = 0;
			uint64_t late = 0;
			uint64_t waiting = 0;
			uint64_t overflowDropped = 0;
			uint64_t staleDropped = 0;
			uint64_t queueDropped = 0;
			uint64_t submits = 0;
			uint64_t duplicateSubmits = 0;
			uint64_t nonMonotonicSubmits = 0;
			uint64_t noLaneOffers = 0;
			uint64_t p1LateDrops = 0;
			uint64_t lastP1LateSeq = 0;
			uint64_t onP1PublishedExceptions = 0;
			uint64_t p1Signals = 0;
			uint64_t lastSubmittedSeq = 0;
			uint64_t p1ToSubmitCount = 0;
			double p1ToSubmitMeanMs = 0.0;
			double p1ToSubmitP95Ms = 0.0;
			double p1ToSubmitMaxMs = 0.0;
		};

		// Optional test hooks for unit testing without a full SkeletonModule.
		using P1ReadyCheck = std::function<int(uint64_t seq)>;   // 1 = published, 0 = not ready, -1 = no lane
		using NoLaneOfferFn = std::function<void(uint64_t seq, const VpvAnalysisLumaSource& src)>;

		MotionFeed();
		~MotionFeed();

		MotionFeed(const MotionFeed&) = delete;
		MotionFeed& operator=(const MotionFeed&) = delete;

		// Lifecycle (exact 4-step shutdown order):
		//   Attach: binds host + producer, reopens feed, subscribes to skeleton kP1HalfLuma published signal.
		//   DetachSignal: unsubscribes from skeleton published signal and waits for any in-flight callback.
		//   Close: marks closed, empties entry list, releases all frame keep-alives outside mutex_.
		void Attach(const void* host, std::shared_ptr<Producer> producer);
		void DetachSignal();
		void Close();

		// Optional unit-test seam (null = default skeleton IExternalDemand / OfferP1CpuSource).
		void SetTestP1Hooks(P1ReadyCheck readyCheck, NoLaneOfferFn offerFn);

		// Render/host configuration sync (called from PlanProducer / RunQueueWalk).
		void SyncConfig(const Config& cfg);

		// Signal 1: Frame arrived (converted or bypassed unconverted). Deduplicated by (seq, generation).
		// Adds entry and pumps.
		void OnArrival(Entry entry);

		// Signal 2: Skeleton published P1 for `seq` (called on lane processor thread with zero locks held).
		// Wake-up only; Pump checks the slot itself. Guaranteed noexcept (S5: catches, counts, logs).
		void OnP1Published(uint64_t seq) noexcept;

		// Signal 3: Frame `seq` is now being shown (OnFrameDequeued, render thread).
		// Drops entries <= seq (counting unsubmitted current-gen entries as late) and pumps. Never waits.
		void OnTaken(uint64_t seq, uint64_t generation);

		// Signal 4: Queue events from VectorEngineExtension::OnQueue (Drop, Flush, Reset, LiveQueueReset,
		// Gap, Discontinuity, FormatChange).
		void OnQueueEvent(const RendererExtension::QueueFacts& f);

		// Safety-net pump called by RunQueueWalk (no second Submit caller).
		void Pump();

		struct P1FallbackState
		{
			bool noLaneActive = false;
			bool p1LateActive = false;
			bool cleanLaneActive = false;
			uint64_t noLaneOffers = 0;
			uint64_t p1LateDrops = 0;
			uint64_t lastP1LateSeq = 0;
		};

		bool Engaged() const;
		uint64_t EngagedGeneration() const;
		bool Closed() const;
		bool HasOrPassed(uint64_t seq, uint64_t generation) const;
		bool HasSubmittedOrTaken(uint64_t seq, uint64_t generation) const;
		bool HasWaitingAfter(uint64_t seq, uint64_t generation) const;
		uint64_t LastSubmittedSeq(uint64_t generation) const;
		P1FallbackState GetP1FallbackState() const;
		Stats SnapshotStats() const;
		std::string StatusSegment() const;

	private:
		struct PendingOffer
		{
			uint64_t seq = 0;
			uint64_t generation = 0;
			uint64_t offerId = 0;
			VpvAnalysisLumaSource source;
		};
		static int64_t QueryQpcNow() noexcept;
		static double QpcTicksPerMs() noexcept;
		static void EmitLogs(const std::vector<std::string>& logs);
		void RunOffersOutsideLock(const std::vector<PendingOffer>& offers, const void* host, const NoLaneOfferFn& testOffer);
		void ResetStreamStateLocked();
		int CheckP1StateLocked(uint64_t seq, std::vector<VpSkeleton::LaneLease>& leasesOut,
			const P1ReadyCheck& testReady, bool& hasLaneOut);
		void PumpLocked(std::vector<Entry>& releasedOut, std::vector<std::string>& logsOut,
			std::vector<VpSkeleton::LaneLease>& leasesOut, std::vector<PendingOffer>& offersOut,
			const P1ReadyCheck& testReady);
		void PumpWithSideEffects();
		void RecordP1ToSubmitMsLocked(double ms);

		mutable std::mutex lifecycleMutex_;   // serializes Attach vs DetachSignal (never acquired inside OnP1Published or mutex_)
		mutable std::mutex mutex_;
		const void* host_ = nullptr;
		std::shared_ptr<Producer> producer_;
		std::atomic<uint64_t> publishedToken_{ 0 };
		bool closed_ = true;
		bool configSynced_ = false;

		Config cfg_;
		bool engaged_ = false;
		uint64_t engagedGen_ = 0;
		bool prevKnown_ = false;
		uint64_t prevGen_ = 0;
		bool pendingForceBreak_ = false;   // latched on Gap(seq<=0) / BacklogFlush(seq<=0) when entries_ is empty
		DejudderPolicy::MotionAheadFrame prevFrame_;

		uint64_t lastTakenSeq_ = 0;
		uint64_t lastSubmittedSeq_ = 0;
		uint64_t lastSubmittedGen_ = 0;
		uint64_t nextOfferId_ = 0;
		bool p1FallbackNoLane_ = false;
		bool p1FallbackLate_ = false;
		bool p1CleanLaneSeen_ = false;
		std::atomic<uint64_t> onP1PublishedExceptions_{ 0 };

		std::deque<Entry> entries_;
		std::vector<uint64_t> pendingGapSeqs_;   // active QueueEvent::Gap seqs (> lastTakenSeq_) waiting for OnTaken

		// Small ring for P1-published timestamps that arrive slightly ahead of MotionFeed::OnArrival.
		struct EarlyP1Stamp { uint64_t seq = 0; uint64_t gen = 0; int64_t qpc = 0; };
		static constexpr size_t kEarlyP1Ring = 32;
		std::array<EarlyP1Stamp, kEarlyP1Ring> earlyP1_{};

		// Recent submitted seqs ring to detect any duplicate submit bug (T3 invariant).
		static constexpr size_t kSubmittedRing = 64;
		struct SubmittedStamp { uint64_t seq = 0; uint64_t gen = 0; };
		std::array<SubmittedStamp, kSubmittedRing> submittedRing_{};
		size_t submittedRingHead_ = 0;

		// P1-to-Submit latency ring for p95 reporting.
		static constexpr size_t kLatencyRing = 256;
		std::array<double, kLatencyRing> p1ToSubmitRing_{};
		size_t p1ToSubmitRingCount_ = 0;
		size_t p1ToSubmitRingHead_ = 0;
		double p1ToSubmitSumMs_ = 0.0;
		double p1ToSubmitMaxMs_ = 0.0;

		Stats stats_;
		P1ReadyCheck testP1Ready_;
		NoLaneOfferFn testNoLaneOffer_;
	};
}
