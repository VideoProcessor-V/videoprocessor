// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Y1b: the skeleton's P2 feed. The motion engine tells it (IVectorEngine::SetP2PublishSink, on the NVOF producer's worker) that a P2 pair was
// accepted by its slot; the feed claims, stamps and publishes the lane slot of the pair's later frame right away, AHEAD of the frame's seal,
// instead of waiting for the render thread's FeedEngine to find the field (Begin / AfterRender).
//
// Claim protocol (the lane's own, core/LaneRunner.h PrepareJob; SK-W lease rules):
//   lease = LeaseFor(host, kP2VectorPair)          the lane state is held for the call; an empty lease = no external demand (counted)
//   LaneAncestors(P2, to, scratch, pins)           the input pins BEFORE the claim: nothing is claimed while an input (P1) is missing
//   Claim(to, Provenance::AheadOfa)                TooEarly / ReleasePending: unpin and PARK (bounded ring, drained at Begin / AfterRender)
//   hdr.honoured = lease.indicator->StampOf(to)    K1: read AFTER the pins, never the engine-time stamp of the field
//   Publish, Unpin
// A pair whose publish generation is no longer the slot's (a discontinuity since the pair was computed) is dropped, counted.
// The two entry points (the sink on the worker, Drain on the render thread) never claim at the same time (one mutex): the slot protocol has
// ONE producer per product. The common path allocates nothing (the pending ring is a fixed array).
//
// Global usability of the pair is a FACT (P2Published::globalUsable, kept in EngineFieldFacts), never a gate on the publish.
//
// Header only; C++14.
#pragma once

#include <VP-V/core/LaneLease.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/modules/motion/estimation/VectorProducts.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>

namespace Vpv
{
	namespace Skeleton
	{
		class P2LaneFeed
		{
		public:
			static constexpr size_t kPendingCap = 16;
			using LeaseFn = std::function<VpSkeleton::LaneLease()>;
			using GenerationFn = std::function<uint64_t()>;   // P2Slot::Generation (empty: no guard)

			enum class Outcome : uint8_t { Published, Parked, Stale, NoLease, GenerationMoved };

			struct Counters
			{
				uint64_t offered = 0;            // pairs the engine's slot announced
				uint64_t published = 0;          // lane slots published (provenance AheadOfa)
				uint64_t parked = 0;             // attempts that had to wait (inputs missing, ring not there yet, release pending)
				uint64_t retried = 0;            // parked pairs tried again
				uint64_t overwritten = 0;        // parked pairs pushed out of the bounded ring (the oldest goes)
				uint64_t stale = 0;              // the frame already left the ring / was published (a claim failure)
				uint64_t noLease = 0;            // no lane / no P2 product in the graph at the time
				uint64_t generationDropped = 0;  // the slot's generation moved on (a discontinuity)
				uint64_t pending = 0;            // parked right now
			};

			P2LaneFeed(LeaseFn lease, GenerationFn generation) : lease_(std::move(lease)), generation_(std::move(generation)) {}
			P2LaneFeed(const P2LaneFeed&) = delete;
			P2LaneFeed& operator=(const P2LaneFeed&) = delete;

			// The sink (the producer's worker). Never throws.
			Outcome Offer(const VpMotion::P2Published& p)
			{
				offered_.fetch_add(1, std::memory_order_relaxed);
				Outcome o;
				{
					std::lock_guard<std::mutex> claim(claimMutex_);
					o = Attempt(p);
				}
				if (o == Outcome::Parked)
					Park(p);
				return o;
			}

			// Render thread (Begin / AfterRender): tries the parked pairs again, oldest first. Returns how many are still parked.
			size_t Drain()
			{
				std::array<VpMotion::P2Published, kPendingCap> take;
				size_t n = 0;
				{
					std::lock_guard<std::mutex> lock(ringMutex_);
					n = count_;
					for (size_t i = 0; i < n; ++i)
						take[i] = ring_[(head_ + i) % kPendingCap];
					count_ = 0;
					head_ = 0;
				}
				for (size_t i = 0; i < n; ++i)
				{
					retried_.fetch_add(1, std::memory_order_relaxed);
					Outcome o;
					{
						std::lock_guard<std::mutex> claim(claimMutex_);
						o = Attempt(take[i]);
					}
					if (o == Outcome::Parked)
						Park(take[i]);
				}
				return Pending();
			}

			// For a publisher on the render thread that writes into the same P2 slot (FeedEngine's own claim): one claimant at a time.
			std::unique_lock<std::mutex> LockClaim() { return std::unique_lock<std::mutex>(claimMutex_); }

			// Tests only: called after the input pins and the claim, right before the stamp read (null in production).
			void SetAfterPinsHookForTesting(std::function<void()> hook) { afterPinsHook_ = std::move(hook); }

			size_t Pending() const
			{
				std::lock_guard<std::mutex> lock(ringMutex_);
				return count_;
			}

			Counters Read() const
			{
				Counters c;
				c.offered = offered_.load(std::memory_order_relaxed);
				c.published = published_.load(std::memory_order_relaxed);
				c.parked = parked_.load(std::memory_order_relaxed);
				c.retried = retried_.load(std::memory_order_relaxed);
				c.overwritten = overwritten_.load(std::memory_order_relaxed);
				c.stale = stale_.load(std::memory_order_relaxed);
				c.noLease = noLease_.load(std::memory_order_relaxed);
				c.generationDropped = generationDropped_.load(std::memory_order_relaxed);
				c.pending = Pending();
				return c;
			}

		private:
			Outcome Attempt(const VpMotion::P2Published& p)
			{
				if (generation_ && generation_() != p.generation)
				{
					generationDropped_.fetch_add(1, std::memory_order_relaxed);
					return Outcome::GenerationMoved;
				}
				const VpSkeleton::LaneLease lease = lease_ ? lease_() : VpSkeleton::LaneLease();   // holds the lane state for this call
				VpSkeleton::SlotSet* set = lease.table ? lease.table->Find(VpSkeleton::kP2VectorPair) : nullptr;
				if (!set)
				{
					noLease_.fetch_add(1, std::memory_order_relaxed);
					return Outcome::NoLease;
				}
				VpAncestry::Header scratch;
				VpSkeleton::LaneInputs pins;
				if (!lease.table->LaneAncestors(VpSkeleton::kP2VectorPair, p.to, scratch, pins))
				{
					parked_.fetch_add(1, std::memory_order_relaxed);   // an input (P1) is not published yet: nothing was claimed
					return Outcome::Parked;
				}
				VpSkeleton::LaneTicket ticket;
				const VpSkeleton::ClaimResult cr = set->Claim(p.to, VpAncestry::Provenance::AheadOfa, ~uint64_t(0), &ticket);
				if (cr == VpSkeleton::ClaimResult::TooEarly || cr == VpSkeleton::ClaimResult::ReleasePending)
				{
					pins.Unpin();
					parked_.fetch_add(1, std::memory_order_relaxed);
					return Outcome::Parked;
				}
				if (cr != VpSkeleton::ClaimResult::Claimed)
				{
					pins.Unpin();
					stale_.fetch_add(1, std::memory_order_relaxed);   // Stale / out of range: the frame left the ring (or already has its content)
					return Outcome::Stale;
				}
				VpAncestry::Header& hdr = set->LaneHeader(ticket);
				hdr.ancestors = scratch.ancestors;
				hdr.ancestorCount = scratch.ancestorCount;
				hdr.chainReduced = scratch.chainReduced;
				hdr.reads = scratch.reads;
				if (afterPinsHook_)
					afterPinsHook_();   // tests only: a late event raised here lands between the pins and the stamp read
				// K1: the stamp of the pair's later frame is read AFTER the pins (a late event then either precedes this read, and is honoured, or
				// the seal sees the mismatch and the reader goes live). Never the stamp the engine made the field under.
				hdr.honoured = lease.indicator ? lease.indicator->StampOf(p.to) : VpIndicator::Stamp();
				const VpSkeleton::PublishResult pr = set->Publish(ticket);
				pins.Unpin();
				if (pr == VpSkeleton::PublishResult::Published)
				{
					published_.fetch_add(1, std::memory_order_relaxed);
					return Outcome::Published;
				}
				stale_.fetch_add(1, std::memory_order_relaxed);
				return Outcome::Stale;
			}

			void Park(const VpMotion::P2Published& p)
			{
				std::lock_guard<std::mutex> lock(ringMutex_);
				if (count_ == kPendingCap)
				{
					head_ = (head_ + 1) % kPendingCap;   // the oldest goes
					--count_;
					overwritten_.fetch_add(1, std::memory_order_relaxed);
				}
				ring_[(head_ + count_) % kPendingCap] = p;
				++count_;
			}

			LeaseFn lease_;
			GenerationFn generation_;
			std::function<void()> afterPinsHook_;
			std::mutex claimMutex_;                 // one claimant at a time (the slot protocol has one producer per product)
			mutable std::mutex ringMutex_;
			std::array<VpMotion::P2Published, kPendingCap> ring_;
			size_t head_ = 0, count_ = 0;
			std::atomic<uint64_t> offered_{ 0 }, published_{ 0 }, parked_{ 0 }, retried_{ 0 }, overwritten_{ 0 }, stale_{ 0 }, noLease_{ 0 }, generationDropped_{ 0 };
		};
	}
}
