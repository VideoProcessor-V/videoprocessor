// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>
#include "MotionFeed.h"

#include <DebugLog.h>
#include <VP-V/core/AnalysisLane.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/input/source_analysis/lane/P1CpuFill.h>

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <exception>

namespace MotionAhead
{
	int64_t MotionFeed::QueryQpcNow() noexcept
	{
		LARGE_INTEGER now{};
		QueryPerformanceCounter(&now);
		return static_cast<int64_t>(now.QuadPart);
	}

	double MotionFeed::QpcTicksPerMs() noexcept
	{
		static const double ticksPerMs = []() noexcept -> double {
			LARGE_INTEGER freq{};
			if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
				return static_cast<double>(freq.QuadPart) / 1000.0;
			return 0.0;
		}();
		return ticksPerMs;
	}

	MotionFeed::MotionFeed() = default;

	MotionFeed::~MotionFeed()
	{
		DetachSignal();
		Close();
	}

	void MotionFeed::EmitLogs(const std::vector<std::string>& logs)
	{
		for (const std::string& line : logs)
			DebugLog::Log("%s", line.c_str());
	}

	void MotionFeed::RunOffersOutsideLock(const std::vector<PendingOffer>& offers, const void* host, const NoLaneOfferFn& testOffer)
	{
		for (const PendingOffer& o : offers)
		{
			if (testOffer)
				testOffer(o.seq, o.source);
			else if (host != nullptr)
				Vpv::FrameAnalysis::OfferP1CpuSource(host, o.seq, o.source);
		}
	}

	void MotionFeed::ResetStreamStateLocked()
	{
		prevKnown_ = false;
		prevGen_ = 0;
		pendingForceBreak_ = false;
		engaged_ = false;
		engagedGen_ = 0;
		lastTakenSeq_ = 0;
		lastSubmittedSeq_ = 0;
		lastSubmittedGen_ = 0;
		p1FallbackNoLane_ = false;
		p1FallbackLate_ = false;
		p1CleanLaneSeen_ = false;
		earlyP1_.fill(EarlyP1Stamp{});
		submittedRing_.fill(SubmittedStamp{});
		submittedRingHead_ = 0;
		pendingGapSeqs_.clear();
	}

	void MotionFeed::Attach(const void* host, std::shared_ptr<Producer> producer)
	{
		// Serialize Attach vs DetachSignal/Close so a closed feed can never remain subscribed.
		std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);
		const uint64_t oldToken = publishedToken_.exchange(0u, std::memory_order_acq_rel);
		if (oldToken != 0u)
		{
			if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
				demand->UnsubscribePublished(oldToken);
		}
		std::vector<Entry> released;
		bool nowClosed = true;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			host_ = host;
			producer_ = std::move(producer);
			closed_ = (producer_ == nullptr);
			nowClosed = closed_;
			configSynced_ = false;
			cfg_.generation = 0;
			ResetStreamStateLocked();
			if (closed_)
			{
				released.assign(std::make_move_iterator(entries_.begin()),
					std::make_move_iterator(entries_.end()));
				entries_.clear();
				stats_.waiting = 0;
			}
		}
		released.clear();

		if (host != nullptr && !nowClosed)
		{
			if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
			{
				const std::weak_ptr<MotionFeed> weakSelf = weak_from_this();
				const uint64_t token = demand->SubscribePublished(
					host,
					VpSkeleton::kP1HalfLuma,
					[weakSelf](VpSkeleton::ProductId id, uint64_t seq) {
						if (id != VpSkeleton::kP1HalfLuma)
							return;
						if (const std::shared_ptr<MotionFeed> self = weakSelf.lock())
							self->OnP1Published(seq);
					});
				publishedToken_.store(token, std::memory_order_release);
			}
		}
	}

	void MotionFeed::DetachSignal()
	{
		std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);
		const uint64_t token = publishedToken_.exchange(0u, std::memory_order_acq_rel);
		if (token != 0u)
		{
			if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
				demand->UnsubscribePublished(token);
		}
	}

	void MotionFeed::Close()
	{
		std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);
		std::vector<Entry> released;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			closed_ = true;
			configSynced_ = false;
			cfg_.generation = 0;
			producer_.reset();
			ResetStreamStateLocked();
			released.assign(std::make_move_iterator(entries_.begin()),
				std::make_move_iterator(entries_.end()));
			entries_.clear();
			stats_.waiting = 0;
		}
		// Frame keep-alives released strictly AFTER unlocking mutex_.
		released.clear();
	}

	void MotionFeed::SetTestP1Hooks(P1ReadyCheck readyCheck, NoLaneOfferFn offerFn)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		testP1Ready_ = std::move(readyCheck);
		testNoLaneOffer_ = std::move(offerFn);
	}

	void MotionFeed::SyncConfig(const Config& cfg)
	{
		std::vector<Entry> released;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			const uint64_t prevGen = cfg_.generation;
			cfg_ = cfg;
			if (prevGen != 0 && (cfg_.generation == 0 || cfg_.generation < prevGen))
				cfg_.generation = prevGen;   // never erase or roll stream generation backwards from a stale SyncConfig
			configSynced_ = true;
			if (cfg_.queueCapacity < 4)
				cfg_.queueCapacity = 4;
			if (prevGen != 0 && cfg_.generation != 0 && cfg_.generation != prevGen)
			{
				ResetStreamStateLocked();
				std::deque<Entry> kept;
				for (Entry& e : entries_)
				{
					if (e.generation != cfg_.generation)
					{
						++stats_.staleDropped;
						released.push_back(std::move(e));
					}
					else
					{
						kept.push_back(std::move(e));
					}
				}
				entries_ = std::move(kept);
				stats_.waiting = entries_.size();
			}
		}
		released.clear();
		PumpWithSideEffects();
	}

	void MotionFeed::OnArrival(Entry entry)
	{
		if (entry.seq == 0 || !entry.source.IsValid())
			return;
		std::vector<Entry> released;
		bool shouldPump = false;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (closed_ || !producer_)
			{
				released.push_back(std::move(entry));
			}
			else
			{
				if (cfg_.generation == 0 && entry.generation != 0)
					cfg_.generation = entry.generation;
				if (entry.generation == 0)
					entry.generation = cfg_.generation;
				if (entry.arrivedQpc == 0)
					entry.arrivedQpc = QueryQpcNow();

				// Stale generation or already shown or already handed over: drop cleanly outside lock.
				const bool staleGen = (cfg_.generation != 0 && entry.generation != cfg_.generation);
				const bool alreadyTaken = (lastTakenSeq_ > 0 && entry.seq <= lastTakenSeq_ && !staleGen);
				const bool alreadySubmitted = (lastSubmittedGen_ == entry.generation && entry.seq <= lastSubmittedSeq_);
				if (staleGen || alreadyTaken || alreadySubmitted)
				{
					if (staleGen)
						++stats_.staleDropped;
					released.push_back(std::move(entry));
				}
				else
				{
					// Deduplicate by seq: if already queued, keep existing entry (updating richer metadata if needed).
					// Never clear queueGapBarrier set by OnQueueEvent(Gap).
					bool found = false;
					for (Entry& existing : entries_)
					{
						if (existing.seq == entry.seq && existing.generation == entry.generation)
						{
							if (!existing.queueGapBarrier)
							{
								if (!entry.pendingEpochBoundary && entry.generation == cfg_.generation)
									existing.pendingEpochBoundary = false;
								else if (entry.pendingEpochBoundary)
									existing.pendingEpochBoundary = true;
							}
							if (entry.gapBefore)
								existing.gapBefore = true;
							if (entry.steadySubRateGap)
								existing.steadySubRateGap = true;
							if (entry.sourceDiscontinuity)
								existing.sourceDiscontinuity = true;
							if (entry.rateHz > 0.0 && existing.rateHz <= 0.0)
								existing.rateHz = entry.rateHz;
							found = true;
							break;
						}
					}
					if (found)
					{
						released.push_back(std::move(entry));
					}
					else
					{
						// Pick up any early P1-published timestamp recorded before OnArrival entered.
						const EarlyP1Stamp& stamp = earlyP1_[entry.seq % kEarlyP1Ring];
						if (stamp.seq == entry.seq && (stamp.gen == 0 || stamp.gen == entry.generation) &&
							stamp.qpc > 0 && entry.p1PublishedQpc == 0)
							entry.p1PublishedQpc = stamp.qpc;

						// Apply any active QueueEvent::Gap barrier whose gap frame has not yet been taken.
						uint64_t matchGapSeq = 0;
						for (uint64_t g : pendingGapSeqs_)
						{
							if (g > lastTakenSeq_ && g <= entry.seq && g > matchGapSeq)
								matchGapSeq = g;
						}
						if (matchGapSeq > 0)
						{
							entry.queueGapBarrier = true;
							if (matchGapSeq > entry.queueGapSeq)
								entry.queueGapSeq = matchGapSeq;
							if (entry.seq == matchGapSeq)
								entry.gapBefore = true;
						}

						// Keep entries_ sorted strictly ascending by seq (oldest first).
						if (entries_.empty() || entries_.back().seq < entry.seq)
						{
							entries_.push_back(std::move(entry));
						}
						else
						{
							auto pos = entries_.begin();
							while (pos != entries_.end() && pos->seq < entry.seq)
								++pos;
							entries_.insert(pos, std::move(entry));
						}
						// Hard limit = queue capacity; oldest dropped and counted.
						const size_t cap = (std::max<size_t>)(4u, cfg_.queueCapacity);
						while (entries_.size() > cap)
						{
							released.push_back(std::move(entries_.front()));
							entries_.pop_front();
							++stats_.overflowDropped;
						}
					}
					shouldPump = true;
				}
			}
			stats_.waiting = entries_.size();
		}
		released.clear();
		if (shouldPump)
			PumpWithSideEffects();
	}

	void MotionFeed::OnP1Published(uint64_t seq) noexcept
	{
		if (seq == 0)
			return;
		try
		{
			const int64_t nowQpc = QueryQpcNow();
			bool shouldPump = false;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				++stats_.p1Signals;
				earlyP1_[seq % kEarlyP1Ring] = EarlyP1Stamp{ seq, cfg_.generation, nowQpc };
				if (closed_ || !producer_)
					return;
				for (Entry& e : entries_)
				{
					if (e.seq != seq || e.p1PublishedQpc != 0)
						continue;
					if (cfg_.generation != 0 && e.generation != cfg_.generation)
						continue;
					e.p1PublishedQpc = nowQpc;
					break;
				}
				shouldPump = true;
			}
			if (shouldPump)
				PumpWithSideEffects();
		}
		catch (const std::exception& e)
		{
			const uint64_t count = onP1PublishedExceptions_.fetch_add(1u, std::memory_order_relaxed) + 1u;
			if ((count & (count - 1u)) == 0u)
			{
				try
				{
					DebugLog::Log("MotionFeed::OnP1Published: caught exception #%llu on seq=%llu: %s",
						static_cast<unsigned long long>(count),
						static_cast<unsigned long long>(seq),
						e.what() ? e.what() : "std::exception");
				}
				catch (...)
				{
				}
			}
		}
		catch (...)
		{
			const uint64_t count = onP1PublishedExceptions_.fetch_add(1u, std::memory_order_relaxed) + 1u;
			if ((count & (count - 1u)) == 0u)
			{
				try
				{
					DebugLog::Log("MotionFeed::OnP1Published: caught unknown exception #%llu on seq=%llu",
						static_cast<unsigned long long>(count),
						static_cast<unsigned long long>(seq));
				}
				catch (...)
				{
				}
			}
		}
	}

	void MotionFeed::OnTaken(uint64_t seq, uint64_t generation)
	{
		std::vector<Entry> released;
		bool shouldPump = false;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (generation != 0 && cfg_.generation != 0 && generation < cfg_.generation)
				return;   // ignore delayed OnTaken for an older generation so stream state never rolls backwards
			if (generation != 0 && cfg_.generation != generation)
			{
				cfg_.generation = generation;
				ResetStreamStateLocked();
				lastTakenSeq_ = seq;
			}
			else if (seq > lastTakenSeq_)
			{
				lastTakenSeq_ = seq;
			}
			bool clearedGap = false;
			if (!pendingGapSeqs_.empty() && lastTakenSeq_ > 0)
			{
				const size_t before = pendingGapSeqs_.size();
				pendingGapSeqs_.erase(
					std::remove_if(pendingGapSeqs_.begin(), pendingGapSeqs_.end(),
						[this](uint64_t g) { return g <= lastTakenSeq_; }),
					pendingGapSeqs_.end());
				if (pendingGapSeqs_.size() != before)
					clearedGap = true;
			}
			while (!entries_.empty())
			{
				const Entry& front = entries_.front();
				const bool staleGen = (cfg_.generation != 0 && front.generation != cfg_.generation);
				if (staleGen)
				{
					++stats_.staleDropped;
					released.push_back(std::move(entries_.front()));
					entries_.pop_front();
					continue;
				}
				if (front.seq <= seq)
				{
					// Shown before it was handed over: the one drop for lateness before Submit.
					++stats_.late;
					if (front.waitedForP1 && !front.queueGapBarrier)
					{
						++stats_.p1LateDrops;
						stats_.lastP1LateSeq = front.seq;
						p1FallbackLate_ = true;
						p1CleanLaneSeen_ = false;
					}
					released.push_back(std::move(entries_.front()));
					entries_.pop_front();
					continue;
				}
				break;
			}
			for (Entry& e : entries_)
			{
				if (e.queueGapBarrier && e.queueGapSeq > 0 && e.queueGapSeq <= lastTakenSeq_)
				{
					e.queueGapBarrier = false;
					e.queueGapSeq = 0;
					clearedGap = true;
				}
			}
			if (clearedGap)
			{
				prevKnown_ = false;
				pendingForceBreak_ = true;
			}
			shouldPump = (!closed_ && producer_ != nullptr);
			stats_.waiting = entries_.size();
		}
		released.clear();
		if (shouldPump)
			PumpWithSideEffects();
	}

	void MotionFeed::OnQueueEvent(const RendererExtension::QueueFacts& f)
	{
		std::vector<Entry> released;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			switch (f.kind)
			{
			case RendererExtension::QueueEvent::Drop:
				// Drift drop / backlog drop: f.seq names the survivor (when > 0); entries before it leave,
				// survivor starts a new run, pairs already made stay intact (A7).
				if (f.seq > 0)
				{
					const uint64_t survivor = static_cast<uint64_t>(f.seq);
					while (!entries_.empty() && entries_.front().seq < survivor)
					{
						released.push_back(std::move(entries_.front()));
						entries_.pop_front();
						++stats_.queueDropped;
					}
					if (!pendingGapSeqs_.empty())
					{
						pendingGapSeqs_.erase(
							std::remove_if(pendingGapSeqs_.begin(), pendingGapSeqs_.end(),
								[survivor](uint64_t g) { return g < survivor; }),
							pendingGapSeqs_.end());
					}
					bool markedSurvivor = false;
					for (Entry& e : entries_)
					{
						if (e.queueGapBarrier && e.queueGapSeq > 0 && e.queueGapSeq < survivor)
						{
							e.queueGapBarrier = false;
							e.queueGapSeq = 0;
						}
						if (e.seq == survivor)
						{
							e.forceBreakBefore = true;
							markedSurvivor = true;
						}
					}
					if (!markedSurvivor)
						pendingForceBreak_ = true;
				}
				else
				{
					pendingForceBreak_ = true;
				}
				prevKnown_ = false;
				break;
			case RendererExtension::QueueEvent::BacklogFlush:
				// Empty-queue backlog drop notifies BacklogFlush with f.seq <= 0 (no survivor).
				// When a survivor exists (f.seq > 0), Drop already trimmed entries before survivor and marked it.
				// Never clear lastSubmittedSeq_ / submittedRing_ on BacklogFlush so already-submitted frames never duplicate.
				if (f.seq <= 0)
				{
					released.assign(std::make_move_iterator(entries_.begin()),
						std::make_move_iterator(entries_.end()));
					entries_.clear();
					pendingGapSeqs_.clear();
					stats_.queueDropped += released.size();
					prevKnown_ = false;
					pendingForceBreak_ = true;
				}
				break;
			case RendererExtension::QueueEvent::Flush:
			case RendererExtension::QueueEvent::Reset:
			case RendererExtension::QueueEvent::LiveQueueReset:
			case RendererExtension::QueueEvent::Discontinuity:
			case RendererExtension::QueueEvent::FormatChange:
				// Never copy Bill's QueueFacts::generation into cfg_.generation (different namespace from
				// MotionValidity::StreamGeneration()); SyncConfig / OnTaken remain the single source of truth.
				released.assign(std::make_move_iterator(entries_.begin()),
					std::make_move_iterator(entries_.end()));
				entries_.clear();
				stats_.queueDropped += released.size();
				ResetStreamStateLocked();
				break;
			case RendererExtension::QueueEvent::Gap:
				// Entries from the gap frame on wait until that frame is taken (WALK:571-577).
				// queueGapBarrier cannot be cleared by subsequent OnArrival dedup.
				// When f.seq <= 0 (unknown gap seq from production NotifyQueue), break the front entry if queued,
				// OR latch pendingForceBreak_ so the next arriving frame still passes breakBefore=true to Producer.
				if (f.seq > 0)
				{
					const uint64_t gapSeq = static_cast<uint64_t>(f.seq);
					if (lastTakenSeq_ > 0 && gapSeq <= lastTakenSeq_)
					{
						// Gap frame was already taken: never install a barrier that cannot be released.
						if (lastSubmittedGen_ == cfg_.generation && gapSeq > lastSubmittedSeq_)
						{
							prevKnown_ = false;
							pendingForceBreak_ = true;
						}
					}
					else
					{
						if (std::find(pendingGapSeqs_.begin(), pendingGapSeqs_.end(), gapSeq) == pendingGapSeqs_.end())
						{
							const size_t maxPendingGaps = (std::max<size_t>)(1u, cfg_.queueCapacity);
							if (pendingGapSeqs_.size() >= maxPendingGaps)
							{
								std::sort(pendingGapSeqs_.begin(), pendingGapSeqs_.end());
								pendingGapSeqs_.erase(pendingGapSeqs_.begin(),
									pendingGapSeqs_.begin() + (pendingGapSeqs_.size() - maxPendingGaps + 1u));
								// Collapse evicted older barrier(s) into a forced break on the next submitted pair.
								prevKnown_ = false;
								pendingForceBreak_ = true;
							}
							pendingGapSeqs_.push_back(gapSeq);
						}
						for (Entry& e : entries_)
						{
							if (cfg_.generation != 0 && e.generation != cfg_.generation)
								continue;
							if (e.seq >= gapSeq)
							{
								e.queueGapBarrier = true;
								if (gapSeq > e.queueGapSeq)
									e.queueGapSeq = gapSeq;
							}
							if (e.seq == gapSeq)
								e.gapBefore = true;
						}
					}
				}
				else
				{
					// BH1-1: QueueEvent::Gap with f.seq <= 0 (including OverflowGap and gapBefore on
					// the dequeued frame N) fires before OnTaken(N) pops N. Latch pendingForceBreak_
					// unconditionally so OnTaken(N) cannot discard forceBreakBefore and allow a bogus
					// flow pair across the gap on N+1.
					prevKnown_ = false;
					pendingForceBreak_ = true;
				}
				break;
			default:
				break;
			}
			stats_.waiting = entries_.size();
		}
		released.clear();
	}

	void MotionFeed::Pump()
	{
		PumpWithSideEffects();
	}

	void MotionFeed::PumpWithSideEffects()
	{
		// Keep all LaneLease drops, OfferP1CpuSource / testNoLaneOffer_ calls, frameKeepAlive releases,
		// and DebugLog::Log calls strictly OUTSIDE MotionFeed::mutex_ (Pass 2 MF-2).
		for (int pass = 0; pass < 64; ++pass)
		{
			std::vector<Entry> released;
			std::vector<std::string> logs;
			std::vector<VpSkeleton::LaneLease> leases;
			std::vector<PendingOffer> offers;
			const void* hostSnap = nullptr;
			NoLaneOfferFn testOfferSnap;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				hostSnap = host_;
				testOfferSnap = testNoLaneOffer_;
				const P1ReadyCheck testReadySnap = testP1Ready_;
				if (!closed_ && producer_)
					PumpLocked(released, logs, leases, offers, testReadySnap);
				stats_.waiting = entries_.size();
			}
			// Construct RAII guard immediately upon exiting mutex_ (before EmitLogs / RunOffersOutsideLock)
			// so Offering can never remain wedged on exception, and match exact (offerId, seq, generation).
			// If an exception occurs before RunOffersOutsideLock starts, revert to OfferState::None so the offer is not skipped.
			struct OfferFinishGuard
			{
				MotionFeed* self;
				const std::vector<PendingOffer>* offers;
				bool offerStarted = false;
				~OfferFinishGuard()
				{
					if (!offers || offers->empty())
						return;
					std::lock_guard<std::mutex> lock(self->mutex_);
					for (const PendingOffer& o : *offers)
					{
						for (Entry& e : self->entries_)
						{
							if (e.offerId == o.offerId && e.seq == o.seq &&
								e.generation == o.generation && e.offerState == OfferState::Offering)
							{
								e.offerState = offerStarted ? OfferState::Offered : OfferState::None;
								break;
							}
						}
					}
				}
			} finishGuard{ this, &offers, false };
			released.clear();
			leases.clear();
			EmitLogs(logs);
			if (offers.empty())
				break;
			finishGuard.offerStarted = true;
			RunOffersOutsideLock(offers, hostSnap, testOfferSnap);
		}
	}

	int MotionFeed::CheckP1StateLocked(uint64_t seq, std::vector<VpSkeleton::LaneLease>& leasesOut,
		const P1ReadyCheck& testReady, bool& hasLaneOut)
	{
		if (testReady)
		{
			const int st = testReady(seq);
			hasLaneOut = (st >= 0);
			return st;
		}
		Vpv::Skeleton::IExternalDemand* const demand = Vpv::Skeleton::Demand();
		if (host_ == nullptr || demand == nullptr || !demand->LaneExpected(host_))
		{
			hasLaneOut = false;
			return -1;
		}
		VpSkeleton::LaneLease lease = demand->LeaseFor(host_, VpSkeleton::kP1HalfLuma);
		VpSkeleton::SlotSet* const set = lease.Valid() ? lease.table->Find(VpSkeleton::kP1HalfLuma) : nullptr;
		const bool validLease = lease.Valid();
		const VpIndicator::Indicator* const ind = lease.indicator;
		if (validLease)
			leasesOut.push_back(std::move(lease));   // destroyed strictly AFTER mutex_ unlocks
		if (set == nullptr || !set->LaneGranted())
		{
			// Before Frame 1 seals, the lane is expected but its SlotTable has not been built yet:
			// wait for the lane rather than prematurely falling back to no-lane offer.
			if (!validLease && lastTakenSeq_ == 0)
			{
				hasLaneOut = true;
				return 0;
			}
			hasLaneOut = false;
			return -1;
		}
		hasLaneOut = true;
		// The signal is only a wake-up; the slot is the truth (DESIGN-4K-FEED.md section A).
		return VpSkeleton::PublishedSlotValid(*set, seq, ind) ? 1 : 0;
	}

	void MotionFeed::RecordP1ToSubmitMsLocked(double ms)
	{
		if (!(ms >= 0.0) || !(ms < 60000.0))
			return;
		++stats_.p1ToSubmitCount;
		p1ToSubmitSumMs_ += ms;
		if (ms > p1ToSubmitMaxMs_)
			p1ToSubmitMaxMs_ = ms;
		p1ToSubmitRing_[p1ToSubmitRingHead_] = ms;
		p1ToSubmitRingHead_ = (p1ToSubmitRingHead_ + 1u) % kLatencyRing;
		if (p1ToSubmitRingCount_ < kLatencyRing)
			++p1ToSubmitRingCount_;
	}

	void MotionFeed::PumpLocked(std::vector<Entry>& releasedOut, std::vector<std::string>& logsOut,
		std::vector<VpSkeleton::LaneLease>& leasesOut, std::vector<PendingOffer>& offersOut,
		const P1ReadyCheck& testReady)
	{
		if (closed_ || !configSynced_ || !producer_ || !producer_->Running())
			return;

		const uint64_t generation = cfg_.generation;
		// Drain any stale-generation entries first (even when !engaged_ or activeDepth == 0) so old-stream
		// sequence numbers can never inflate seqAhead or keep frame buffers pinned.
		if (generation != 0 && !entries_.empty())
		{
			std::deque<Entry> kept;
			bool anyStale = false;
			for (const Entry& e : entries_)
			{
				if (e.generation != generation)
				{
					anyStale = true;
					break;
				}
			}
			if (anyStale)
			{
				for (Entry& e : entries_)
				{
					if (e.generation != generation)
					{
						++stats_.staleDropped;
						releasedOut.push_back(std::move(e));
					}
					else
					{
						kept.push_back(std::move(e));
					}
				}
				entries_ = std::move(kept);
			}
		}

		// Look-ahead ceiling (DESIGN-4K-FEED.md section A, Doc 91 C): kMaxLead (6), or 1 on Games 1-ahead shallow queue.
		// Never clamp newly arrived frames to the render thread's stale pre-arrival cfg_.queuedAhead snapshot, which
		// would force frame N+4 at 200 ms (or under a render stall) to wait for OnTaken on the render thread.
		const size_t allowedLead = (cfg_.queueAheadCapacity == 1)
			? 1u
			: static_cast<size_t>(MotionAhead::kMaxLead);

		size_t seqAhead = 0u;
		if (lastTakenSeq_ > 0)
		{
			for (auto it = entries_.rbegin(); it != entries_.rend(); ++it)
			{
				if (generation == 0 || it->generation == generation)
				{
					if (it->seq > lastTakenSeq_)
						seqAhead = static_cast<size_t>(it->seq - lastTakenSeq_);
					break;
				}
			}
		}
		const size_t effectiveQueuedAhead = (std::max)(cfg_.queuedAhead, (std::max)(entries_.size(), seqAhead));
		const size_t engageAhead = cfg_.vectorDemandEnabled
			? static_cast<size_t>(VectorDemand::EngageAhead(cfg_.configuredDepth, cfg_.queueAheadCapacity, cfg_.latencyMode))
			: static_cast<size_t>((std::max)(1, cfg_.configuredDepth));

		if (engaged_ && (engageAhead == 0 || effectiveQueuedAhead == 0 || generation != engagedGen_))
		{
			engaged_ = false;
			char buf[256];
			std::snprintf(buf, sizeof(buf), "Motion ahead: waiting for %zu frames queued ahead (%s)", engageAhead,
				engageAhead == 0 ? "competitive low latency (motion-free)"
				: effectiveQueuedAhead == 0 ? "the queue holds none" : "the sequence broke: skip, seek or reset");
			logsOut.emplace_back(buf);
		}
		else if (!engaged_ && engageAhead > 0 && effectiveQueuedAhead >= engageAhead)
		{
			engaged_ = true;
			engagedGen_ = generation;
			char buf[256];
			std::snprintf(buf, sizeof(buf), "Motion ahead: engaged (%zu frames queued ahead, lead %zu%s)", effectiveQueuedAhead,
				allowedLead,
				cfg_.lowLatencyAllowed ? "; vector engine: shallow queue" : "");
			logsOut.emplace_back(buf);
		}
		if (!engaged_ || cfg_.activeDepth <= 0)
			return;
		const double ticksPerMs = QpcTicksPerMs();

		while (!entries_.empty())
		{
			Entry& front = entries_.front();
			if (generation != 0 && front.generation != generation)
			{
				++stats_.staleDropped;
				releasedOut.push_back(std::move(entries_.front()));
				entries_.pop_front();
				continue;
			}
			if (lastTakenSeq_ > 0 && front.seq <= lastTakenSeq_)
			{
				++stats_.late;
				if (front.waitedForP1 && !front.queueGapBarrier)
				{
					++stats_.p1LateDrops;
					stats_.lastP1LateSeq = front.seq;
					p1FallbackLate_ = true;
					p1CleanLaneSeen_ = false;
				}
				releasedOut.push_back(std::move(entries_.front()));
				entries_.pop_front();
				continue;
			}
			// Duplicate-submit guard & monotonicity accounting (T3 / T2 invariants) BEFORE popping.
			bool inSubmittedRing = false;
			for (const SubmittedStamp& s : submittedRing_)
			{
				if (s.seq == front.seq && s.gen == front.generation)
				{
					inSubmittedRing = true;
					break;
				}
			}
			if (inSubmittedRing)
			{
				++stats_.duplicateSubmits;
				releasedOut.push_back(std::move(entries_.front()));
				entries_.pop_front();
				continue;
			}
			if (lastSubmittedGen_ == front.generation && front.seq <= lastSubmittedSeq_)
			{
				++stats_.nonMonotonicSubmits;
				releasedOut.push_back(std::move(entries_.front()));
				entries_.pop_front();
				continue;
			}
			// Epoch boundary (gap, discontinuity, format change) waits until that frame is taken (WALK:571-577).
			const bool blockingGap = front.gapBefore && !front.steadySubRateGap;
			if (blockingGap || front.pendingEpochBoundary || front.queueGapBarrier || front.sourceDiscontinuity)
				break;

			// Respect look-ahead window above last taken frame: entry waits in feed until within window.
			if (lastTakenSeq_ > 0 && front.seq > lastTakenSeq_ + allowedLead)
				break;

			// Check P1 slot truth (or queue a no-lane offer to run strictly outside mutex_).
			bool hasLane = true;
			const int p1State = CheckP1StateLocked(front.seq, leasesOut, testReady, hasLane);
			if (p1State == 0)
			{
				p1FallbackNoLane_ = false;
				front.waitedForP1 = true;
				break;   // Stop at first unready frame so sequence order is never broken.
			}
			if (!hasLane)
			{
				if (front.offerState == OfferState::Offering)
					break;   // Another thread is currently running OfferP1CpuSource outside mutex_; it will re-pump.
				if (front.offerState == OfferState::None)
				{
					const uint64_t nextId = nextOfferId_ + 1u;
					offersOut.push_back(PendingOffer{ front.seq, front.generation, nextId, front.source });
					front.offerState = OfferState::Offering;
					front.offerId = nextId;
					nextOfferId_ = nextId;
					++stats_.noLaneOffers;
					p1FallbackNoLane_ = true;
					p1CleanLaneSeen_ = false;
					break;   // Unlock, run OfferP1CpuSource outside mutex_, mark Offered, then re-pump cleanly.
				}
			}

			const bool havePrev = prevKnown_ && prevGen_ == front.generation;
			const bool pendingBreak = pendingForceBreak_;
			pendingForceBreak_ = false;
			const bool breakBefore = pendingBreak || front.forceBreakBefore || ComputeMotionAheadBreakBefore(
				front.gapBefore,
				front.filmUpdate,
				cfg_.timingContinuityFixes,
				front.rateHz,
				front.dolbyVisionTunnel,
				havePrev,
				prevFrame_,
				front.aheadFrame,
				cfg_.motionHistoryFixes);

			const int framesAheadOfThis = (lastTakenSeq_ > 0 && front.seq > lastTakenSeq_)
				? static_cast<int>(front.seq - lastTakenSeq_)
				: static_cast<int>((std::max<size_t>)(1u, effectiveQueuedAhead));

			// THE ONLY CALLER OF Producer::Submit FOR LOOK-AHEAD FRAMES.
			producer_->Submit(front.seq, front.generation, front.source, breakBefore, framesAheadOfThis);
			if (hasLane && front.offerState == OfferState::None)
			{
				p1FallbackNoLane_ = false;
				p1FallbackLate_ = false;
				p1CleanLaneSeen_ = true;
			}

			if (front.p1PublishedQpc > 0 && ticksPerMs > 0.0)
			{
				const int64_t nowQpc = QueryQpcNow();
				if (nowQpc >= front.p1PublishedQpc)
					RecordP1ToSubmitMsLocked(static_cast<double>(nowQpc - front.p1PublishedQpc) / ticksPerMs);
			}

			lastSubmittedSeq_ = front.seq;
			lastSubmittedGen_ = front.generation;
			submittedRing_[submittedRingHead_] = SubmittedStamp{ front.seq, front.generation };
			submittedRingHead_ = (submittedRingHead_ + 1u) % kSubmittedRing;
			prevKnown_ = true;
			prevGen_ = front.generation;
			prevFrame_ = front.aheadFrame;
			++stats_.handedOver;
			++stats_.submits;
			stats_.lastSubmittedSeq = front.seq;

			releasedOut.push_back(std::move(entries_.front()));
			entries_.pop_front();
		}
	}

	bool MotionFeed::Engaged() const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return engaged_;
	}

	uint64_t MotionFeed::EngagedGeneration() const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return engagedGen_;
	}

	bool MotionFeed::Closed() const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return closed_;
	}

	bool MotionFeed::HasOrPassed(uint64_t seq, uint64_t generation) const
	{
		if (seq == 0)
			return true;
		std::lock_guard<std::mutex> lock(mutex_);
		if (closed_)
			return true;
		const uint64_t g = (generation != 0) ? generation : cfg_.generation;
		if (cfg_.generation != 0 && g != cfg_.generation)
			return true;
		if (lastTakenSeq_ > 0 && seq <= lastTakenSeq_)
			return true;
		if (lastSubmittedGen_ == g && seq <= lastSubmittedSeq_)
			return true;
		for (const Entry& e : entries_)
		{
			if (e.seq == seq && e.generation == g)
				return true;
		}
		return false;
	}

	bool MotionFeed::HasSubmittedOrTaken(uint64_t seq, uint64_t generation) const
	{
		if (seq == 0)
			return true;
		std::lock_guard<std::mutex> lock(mutex_);
		if (closed_)
			return true;
		const uint64_t g = (generation != 0) ? generation : cfg_.generation;
		if (cfg_.generation != 0 && g != cfg_.generation)
			return true;
		if (lastTakenSeq_ > 0 && seq <= lastTakenSeq_)
			return true;
		if (lastSubmittedGen_ == g && seq <= lastSubmittedSeq_)
			return true;
		return false;
	}

	bool MotionFeed::HasWaitingAfter(uint64_t seq, uint64_t generation) const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (closed_ || !producer_ || !producer_->Running())
			return false;
		const uint64_t g = (generation != 0) ? generation : cfg_.generation;
		for (const Entry& e : entries_)
		{
			if (e.seq > seq && (g == 0 || e.generation == g))
				return true;
		}
		return false;
	}

	uint64_t MotionFeed::LastSubmittedSeq(uint64_t generation) const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		const uint64_t g = (generation != 0) ? generation : cfg_.generation;
		if (g != 0 && lastSubmittedGen_ != g)
			return 0;
		return lastSubmittedSeq_;
	}

	MotionFeed::P1FallbackState MotionFeed::GetP1FallbackState() const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		P1FallbackState fb;
		fb.noLaneActive = p1FallbackNoLane_;
		fb.p1LateActive = p1FallbackLate_;
		fb.cleanLaneActive = p1CleanLaneSeen_;
		fb.noLaneOffers = stats_.noLaneOffers;
		fb.p1LateDrops = stats_.p1LateDrops;
		fb.lastP1LateSeq = stats_.lastP1LateSeq;
		return fb;
	}

	MotionFeed::Stats MotionFeed::SnapshotStats() const
	{
		std::lock_guard<std::mutex> lock(mutex_);
		Stats out = stats_;
		out.waiting = entries_.size();
		out.onP1PublishedExceptions = onP1PublishedExceptions_.load(std::memory_order_relaxed);
		if (out.p1ToSubmitCount > 0)
		{
			out.p1ToSubmitMeanMs = p1ToSubmitSumMs_ / static_cast<double>(out.p1ToSubmitCount);
			out.p1ToSubmitMaxMs = p1ToSubmitMaxMs_;
			if (p1ToSubmitRingCount_ > 0)
			{
				std::array<double, kLatencyRing> sorted = p1ToSubmitRing_;
				std::sort(sorted.begin(), sorted.begin() + p1ToSubmitRingCount_);
				const size_t p95Idx = (p1ToSubmitRingCount_ * 95u) / 100u;
				out.p1ToSubmitP95Ms = sorted[(std::min)(p95Idx, p1ToSubmitRingCount_ - 1u)];
			}
		}
		return out;
	}

	std::string MotionFeed::StatusSegment() const
	{
		const Stats s = SnapshotStats();
		if (s.handedOver == 0 && s.late == 0 && s.waiting == 0 && s.duplicateSubmits == 0 &&
			s.noLaneOffers == 0 && s.p1LateDrops == 0 && s.overflowDropped == 0 &&
			s.nonMonotonicSubmits == 0 && s.onP1PublishedExceptions == 0)
			return std::string();
		char buf[384];
		const int n = std::snprintf(buf, sizeof(buf),
			"motion feed: handed over %llu, late %llu, waiting %llu, dups %llu, no-lane offers %llu, P1 to Submit %.2f ms (p95 %.2f ms, max %.2f ms)",
			static_cast<unsigned long long>(s.handedOver),
			static_cast<unsigned long long>(s.late),
			static_cast<unsigned long long>(s.waiting),
			static_cast<unsigned long long>(s.duplicateSubmits),
			static_cast<unsigned long long>(s.noLaneOffers),
			s.p1ToSubmitMeanMs,
			s.p1ToSubmitP95Ms,
			s.p1ToSubmitMaxMs);
		std::string out = (n > 0) ? std::string(buf) : std::string();
		if (s.p1LateDrops > 0)
			out += ", p1-late drops " + std::to_string(s.p1LateDrops);
		if (s.overflowDropped > 0)
			out += ", overflow " + std::to_string(s.overflowDropped);
		if (s.nonMonotonicSubmits > 0)
			out += ", non-monotonic " + std::to_string(s.nonMonotonicSubmits);
		if (s.onP1PublishedExceptions > 0)
			out += ", p1-cb exceptions " + std::to_string(s.onP1PublishedExceptions);
		return out;
	}
}
