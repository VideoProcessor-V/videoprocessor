// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// D3 / FIX3-D6 (102b CO-DEFAULT-MOTIONAHEAD-U3): zero-wait no-lane CPU owner fill for kP1HalfLuma.
// Built without the precompiled header (pure CPU + VP-V headers only; zero GPU device / zero libplacebo).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/input/source_analysis/lane/P1CpuFill.h>

#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/P1AcquireSource.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Vpv
{
	namespace FrameAnalysis
	{
		namespace
		{
			namespace RE = RendererExtension;

			// Exact catalog owner unit of kP1HalfLuma (core/ProductCatalog.h).
			const char* const kP1CpuUnit = "input/source_analysis/lane";
			constexpr size_t kMaxHosts = 16;   // the skeleton's renderer table (HostSlots)
			// Derived ring capacity (Rule 1): kAheadCeiling ahead frames + current frame + 1 look-back frame.
			constexpr size_t kMaxSourceOffers = static_cast<size_t>(VpSkeleton::kAheadCeiling) + 2u;

			class P1CpuState : public std::enable_shared_from_this<P1CpuState>
			{
			public:
				void Shutdown()
				{
					shutdown_.store(true, std::memory_order_release);
					forceDv12FallbackForTest_.store(false, std::memory_order_release);
					std::vector<VpvAnalysisLumaSource> dropped;   // destroyed AFTER locks unlock
					{
						std::lock_guard<std::mutex> regLock(regMutex_);
						std::lock_guard<std::mutex> lock(mutex_);
						for (HostEntry& h : hosts_)
							for (Offer& o : h.ring)
								dropped.push_back(std::move(o.source));
						hosts_.clear();
						desiredDepth_ = 0;
					}
				}

				void OnEntrance(const void* host)
				{
					if (host == nullptr || shutdown_.load(std::memory_order_acquire))
						return;
					if (Hub::ExtensionHub::Instance().OriginalPathway(host))
						return;
					bool needSync = false;
					{
						std::lock_guard<std::mutex> lock(mutex_);
						if (shutdown_.load(std::memory_order_acquire))
							return;
						for (HostEntry& h : hosts_)
						{
							if (h.host == host)
							{
								++h.entrances;
								break;
							}
						}
						const uint16_t wantDepth = DesiredDepthLocked();
						needSync = !registered_.load(std::memory_order_acquire) || wantDepth != desiredDepth_;
						desiredDepth_ = wantDepth;
					}
					if (needSync)
						SyncRegistration(nullptr);
				}

				void NoteDemand(const void* host, bool active, Skeleton::IExternalDemand* demand = nullptr)
				{
					if (host == nullptr || shutdown_.load(std::memory_order_acquire))
						return;
					if (active && Hub::ExtensionHub::Instance().OriginalPathway(host))
						return;
					{
						std::lock_guard<std::mutex> lock(mutex_);
						if (shutdown_.load(std::memory_order_acquire))
							return;
						HostEntry* entry = FindOrAddLocked(host, active);
						if (entry != nullptr)
							entry->demandActive = active;
						desiredDepth_ = DesiredDepthLocked();
					}
					SyncRegistration(demand);
				}

				void OfferSource(const void* host, uint64_t seq, const VpvAnalysisLumaSource& source,
					Skeleton::IExternalDemand* demand = nullptr)
				{
					if (host == nullptr || !source.IsValid() || shutdown_.load(std::memory_order_acquire)
						|| Hub::ExtensionHub::Instance().OriginalPathway(host))
						return;
					std::vector<VpvAnalysisLumaSource> dropped;   // destroyed AFTER mutex_ unlock (lock-order invariant)
					bool needSync = false;
					{
						std::lock_guard<std::mutex> lock(mutex_);
						if (shutdown_.load(std::memory_order_acquire))
							return;
						HostEntry* entry = FindOrAddLocked(host, true);
						if (entry != nullptr)
						{
							entry->offered = true;
							entry->lastOfferAt = entry->entrances;
							// S1-H1: only wipe on a true large backwards seek outside the active offer window
							// (seq + kMaxSourceOffers < ring.back().seq, written overflow-safe); in-window
							// out-of-order offers such as MotionAheadProducer's (rq.to, rq.from) insert or
							// update in sorted sequence order without dropping newer offers.
							if (!entry->ring.empty() && seq < entry->ring.back().seq
								&& (entry->ring.back().seq - seq) > static_cast<uint64_t>(kMaxSourceOffers))
							{
								for (Offer& o : entry->ring)
									dropped.push_back(std::move(o.source));
								entry->ring.clear();
							}
							auto it = entry->ring.begin();
							while (it != entry->ring.end() && it->seq < seq)
								++it;
							if (it != entry->ring.end() && it->seq == seq)
							{
								dropped.push_back(std::move(it->source));
								it->source = source;
							}
							else
							{
								entry->ring.insert(it, Offer{ seq, source });
								while (entry->ring.size() > kMaxSourceOffers)
								{
									dropped.push_back(std::move(entry->ring.front().source));
									entry->ring.pop_front();
								}
							}
						}
						const uint16_t wantDepth = DesiredDepthLocked();
						needSync = !registered_.load(std::memory_order_acquire) || wantDepth != desiredDepth_;
						desiredDepth_ = wantDepth;
					}
					if (needSync)
						SyncRegistration(demand);
				}

				void Forget(const void* host, Skeleton::IExternalDemand* demand = nullptr)
				{
					if (host == nullptr)
						return;
					std::vector<VpvAnalysisLumaSource> dropped;   // destroyed AFTER mutex_ unlock
					{
						std::lock_guard<std::mutex> lock(mutex_);
						for (size_t i = 0; i < hosts_.size(); ++i)
						{
							if (hosts_[i].host == host)
							{
								for (Offer& o : hosts_[i].ring)
									dropped.push_back(std::move(o.source));
								hosts_.erase(hosts_.begin() + std::ptrdiff_t(i));
								break;
							}
						}
						desiredDepth_ = DesiredDepthLocked();
					}
					SyncRegistration(demand);
				}

				void NoteDv12Fallback(const void* host = nullptr)
				{
					dv12Fallbacks_.fetch_add(1, std::memory_order_relaxed);
					if (host == nullptr)
						return;
					std::lock_guard<std::mutex> lock(mutex_);
					if (HostEntry* entry = FindOrAddLocked(host, false))
						++entry->dv12Fallbacks;
				}

				uint64_t Dv12Fallbacks() const
				{
					return dv12Fallbacks_.load(std::memory_order_relaxed);
				}

				// host == nullptr returns the process-wide aggregate count for legacy callers;
				// non-null host returns the isolated per-host count cleared on Forget.
				uint64_t Dv12Fallbacks(const void* host) const
				{
					if (host == nullptr)
						return dv12Fallbacks_.load(std::memory_order_relaxed);
					std::lock_guard<std::mutex> lock(mutex_);
					for (const HostEntry& h : hosts_)
						if (h.host == host)
							return h.dv12Fallbacks;
					return 0;
				}

				void SetForceDv12FallbackForTesting(bool force)
				{
					forceDv12FallbackForTest_.store(force, std::memory_order_release);
				}

				bool ForceDv12FallbackForTesting() const
				{
					return forceDv12FallbackForTest_.load(std::memory_order_acquire);
				}

				bool HasActiveDemand(const void* host) const
				{
					if (host == nullptr || shutdown_.load(std::memory_order_acquire))
						return false;
					std::lock_guard<std::mutex> lock(mutex_);
					for (const HostEntry& h : hosts_)
						if (h.host == host)
							return h.Active();
					return false;
				}

				bool HasSource(const void* host, uint64_t seq) const
				{
					if (host == nullptr || seq == 0 || shutdown_.load(std::memory_order_acquire))
						return false;
					std::lock_guard<std::mutex> lock(mutex_);
					for (const HostEntry& h : hosts_)
					{
						if (h.host != host)
							continue;
						for (const Offer& o : h.ring)
							if (o.seq == seq)
								return true;
						return false;
					}
					return false;
				}

				bool FindSource(const void* host, uint64_t seq, VpvAnalysisLumaSource& out) const
				{
					if (host == nullptr || shutdown_.load(std::memory_order_acquire))
						return false;
					std::lock_guard<std::mutex> lock(mutex_);
					for (const HostEntry& h : hosts_)
					{
						if (h.host != host)
							continue;
						for (const Offer& o : h.ring)
						{
							if (o.seq == seq)
							{
								out = o.source;
								return true;
							}
						}
						return false;
					}
					return false;
				}

			private:
				struct Offer
				{
					uint64_t seq = 0;
					VpvAnalysisLumaSource source;
				};

				struct HostEntry
				{
					const void* host = nullptr;
					bool demandActive = false;
					bool offered = false;
					uint64_t entrances = 0;
					uint64_t lastOfferAt = 0;
					uint64_t dv12Fallbacks = 0;
					std::deque<Offer> ring;

					bool Active() const
					{
						return demandActive
							|| (offered && entrances >= lastOfferAt
								&& (entrances - lastOfferAt) <= static_cast<uint64_t>(VpSkeleton::kAheadCeiling));
					}
				};

				HostEntry* FindOrAddLocked(const void* host, bool create)
				{
					for (HostEntry& h : hosts_)
						if (h.host == host)
							return &h;
					if (!create || hosts_.size() >= kMaxHosts)
						return nullptr;
					HostEntry added;
					added.host = host;
					hosts_.push_back(std::move(added));
					return &hosts_.back();
				}

				uint16_t DesiredDepthLocked() const
				{
					for (const HostEntry& h : hosts_)
						if (h.Active())
							return VpSkeleton::kAheadCeiling;
					return uint16_t(0);
				}

				VpSkeleton::OwnerFill MakeOwnerFill(uint16_t aheadDepth)
				{
					VpSkeleton::OwnerFill fill;
					fill.renderThreadOnly = false;   // zero render-thread wait: runs on asking worker thread
					fill.frameScoped = false;
					fill.pixelData = true;
					// Derived look-back (Rule 1): current frame + pair-start seq - 1 for motion_ahead_request.
					fill.keepFrames = 2;
					fill.aheadDepth = aheadDepth;
					fill.aheadBy = aheadDepth > 0 ? "motion_ahead" : nullptr;
					std::weak_ptr<P1CpuState> weakSelf = shared_from_this();
					if (aheadDepth > 0)
					{
						fill.aheadActive = [weakSelf](const void* host) -> bool {
							if (host == nullptr || Hub::ExtensionHub::Instance().OriginalPathway(host))
								return false;
							const std::shared_ptr<P1CpuState> self = weakSelf.lock();
							if (!self)
								return false;
							return self->HasActiveDemand(host);
						};
					}
					fill.canFillOffThread = [weakSelf](const void* host, uint64_t seq) -> bool {
						if (host == nullptr || seq == 0 || Hub::ExtensionHub::Instance().OriginalPathway(host))
							return false;
						const std::shared_ptr<P1CpuState> self = weakSelf.lock();
						// Only frames explicitly offered via OfferP1CpuSource may fill off-thread;
						// once entered, fill.fill coordinates atomically with AnalysisLane via
						// SlotSet::Claim / ReadPublishedBytes (and waits for in-flight Claimed/Writing
						// slots), so a concurrent SourceFrameTap arrival never causes a false WrongThread
						// P1 miss or duplicate U3 compute.
						return self && self->HasSource(host, seq);
					};
					fill.fill = [weakSelf](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo,
						VpSkeleton::OwnerFillOutput& out) -> bool {
						if (req.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(req.host))
						{
							out.declineReason = "p1_cpu: original pathway";
							return false;
						}
						const std::shared_ptr<P1CpuState> self = weakSelf.lock();
						if (!self)
						{
							out.declineReason = "p1_cpu: module shut down";
							return false;
						}
						VpvAnalysisLumaSource src;
						if (!self->FindSource(req.host, req.seq, src))
						{
							out.declineReason = "p1_cpu: no source offered for frame";
							return false;
						}
						// A13 / M1 / L1: ONE law for packed Dolby Vision tunnel P1 (12-bit ShareViewOf12, msbShift == 4),
						// matching the analysis lane's tap view byte-for-byte for both limited and full range.
						// When ShareViewOf12 fails on a DV12 source, count the fallback and decline rather than
						// storing 10-bit shift-6 bytes under a 12-bit shift-4 contract.
						const bool isDv12 = (src.format == Vpv::AnalysisLuma::kPackedDolbyVision422);
						VpSkeleton::SourceFrameView view;
						bool haveView = false;
						if (isDv12)
						{
							const bool forced = self->ForceDv12FallbackForTesting();
							haveView = !forced && VpFrameAnalysis::ShareViewOf12(req.seq, src, view, req.host);
							if (!haveView)
							{
								self->NoteDv12Fallback(req.host);
								out.declineReason = forced
									? "p1_cpu: test forced dv12 fallback"
									: "p1_cpu: dv12 ShareViewOf12 failed; refusing 10-bit shift-6 fallback under 12-bit shift-4 contract";
								return false;
							}
						}
						else
						{
							VpFrameAnalysis::DecodeSharedLuma(src);
							haveView = VpFrameAnalysis::SourceViewOf(src, view);
						}
						if (!haveView || !VpFrameAnalysis::P1AcquireSource::IsExactP1TapMsbShiftFor(view.msbShift, isDv12))
						{
							if (isDv12 && haveView)
								self->NoteDv12Fallback(req.host);
							out.declineReason = isDv12
								? "p1_cpu: dv12 tap msbShift mismatch"
								: "p1_cpu: source view unavailable";
							return false;
						}
						const VpSkeleton::Dims dims{ view.width, view.height };
						const size_t halfBytes = VpLaneProducts::HalfLumaBytes(dims);
						// When the analysis lane is active and granted for kP1HalfLuma, coordinate atomically
						// through the lane's SlotSet (Claim -> Writable -> StartWriting -> Publish) so P1CpuFill
						// and LaneRunner::PrepareJob / Seal can never both execute U3 for the same frame.
						VpSkeleton::LaneLease lease;
						Skeleton::IExternalDemand* demand = nullptr;
						if (req.host != nullptr)
						{
							demand = static_cast<Skeleton::IExternalDemand*>(
								Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
							if (demand != nullptr)
								lease = demand->LeaseFor(req.host, VpSkeleton::kP1HalfLuma);
						}
						if (lease.indicator != nullptr && lease.indicator->HandedOver())
						{
							out.lanePending = true;
							out.declineReason = "p1_cpu: lane discontinuity handover";
							return false;
						}
						VpSkeleton::SlotSet* const set = lease.Valid() ? lease.table->Find(VpSkeleton::kP1HalfLuma) : nullptr;
						const std::shared_ptr<const VpSkeleton::CarriedCpuCache> leaseCarried =
							(lease.Owned() && lease.carried)
								? std::static_pointer_cast<const VpSkeleton::CarriedCpuCache>(lease.carried)
								: std::shared_ptr<const VpSkeleton::CarriedCpuCache>();
						// Reuse valid carried P1 bytes before claiming/computing so same-dims rebuilds or !LaneGranted
						// fills never duplicate U3 work.
						if (leaseCarried && (set == nullptr || !VpSkeleton::SlotBlocksCarried(*set, req.seq))
							&& leaseCarried->Copy(VpSkeleton::kP1HalfLuma, req.seq, halfBytes, &out.bytes, lease.indicator))
						{
							if (lease.indicator != nullptr && lease.indicator->HandedOver())
							{
								out.bytes.clear();
								out.lanePending = true;
								out.declineReason = "p1_cpu: lane discontinuity handover";
								return false;
							}
							if (out.bytes.size() == halfBytes)
								return true;
							out.bytes.clear();
						}
						if (set != nullptr && set->LaneGranted())
						{
							if (lease.bytes == nullptr || lease.bytes->Bytes() != halfBytes)
							{
								out.lanePending = true;
								out.declineReason = "p1_cpu: lane buffer size mismatch";
								return false;
							}
							VpSkeleton::LaneTicket ticket;
							bool publishIntoSlot = false;
							const VpSkeleton::ClaimResult cr = set->Claim(
								req.seq, VpSkeleton::Provenance::AheadLane, ~uint64_t(0), &ticket);
							if (cr == VpSkeleton::ClaimResult::Stale)
							{
								VpSkeleton::PublishedRead pr = VpSkeleton::PublishedRead::Absent;
								for (int attempt = 0; attempt < 3; ++attempt)
								{
									out.bytes.clear();
									pr = VpSkeleton::ReadPublishedBytes(lease, VpSkeleton::kP1HalfLuma, req.seq, halfBytes,
										[&out](const uint8_t* bytes, size_t n) {
											out.bytes.assign(bytes, bytes + n);
										});
									if (pr != VpSkeleton::PublishedRead::Recycled)
										break;
								}
								if (lease.indicator != nullptr && lease.indicator->HandedOver())
								{
									out.bytes.clear();
									out.lanePending = true;
									out.declineReason = "p1_cpu: lane discontinuity handover";
									return false;
								}
								if (pr == VpSkeleton::PublishedRead::Copied && out.bytes.size() == halfBytes)
									return true;
								out.bytes.clear();
								const VpSkeleton::SlotWord w = set->WordFor(req.seq);
								const uint64_t slotSeq = set->FrameOf(w);
								if (slotSeq == req.seq &&
									(w.state == VpSkeleton::SlotState::Published ||
									 w.state == VpSkeleton::SlotState::Sealed ||
									 w.state == VpSkeleton::SlotState::Live ||
									 w.state == VpSkeleton::SlotState::LiveLaneOwned))
								{
									out.bytes.clear();
									pr = VpSkeleton::ReadPublishedBytes(lease, VpSkeleton::kP1HalfLuma, req.seq, halfBytes,
										[&out](const uint8_t* bytes, size_t n) {
											out.bytes.assign(bytes, bytes + n);
										});
									if (lease.indicator != nullptr && lease.indicator->HandedOver())
									{
										out.bytes.clear();
										out.lanePending = true;
										out.declineReason = "p1_cpu: lane discontinuity handover";
										return false;
									}
									if (pr == VpSkeleton::PublishedRead::Copied && out.bytes.size() == halfBytes)
										return true;
									out.bytes.clear();
								}
								bool waitTimedOut = false;
								VpSkeleton::SlotWord wDiag = w;
								uint64_t diagSeq = slotSeq;
								if (slotSeq == req.seq &&
									(w.state == VpSkeleton::SlotState::Claimed ||
									 w.state == VpSkeleton::SlotState::Writing) &&
									!memo.OnRenderThread())
								{
									// Off-render-thread caller (e.g. MotionAhead::Producer) raced with an AnalysisLane
									// CPU worker that already claimed this frame's P1 slot: wait up to the contract
									// processing allowance for the active writer to publish, then adopt its bytes
									// with zero duplicate U3 compute and zero P1 miss.
									// Announce the lane-slot wait on our Entry::Filling under SkeletonMemo::mutex_ so
									// a worker holding SlotState::Claimed in LaneRunner::PrepareJob::adopt_ (CopyPublished)
									// immediately breaks the AB-BA cycle and publishes the slot.
									const auto laneWait = memo.EnterLaneWait(
										VpSkeleton::kP1HalfLuma, req.seq, VpSkeleton::AcquireForm::Cpu);
									const auto waitAllowance = std::chrono::microseconds(
										static_cast<int64_t>(DelayBudget::kProcessingAllowanceMs * 1000.0));
									const auto waitDeadline = std::chrono::steady_clock::now() + waitAllowance;
									// L2: progressive backoff derived from DelayBudget::kProcessingAllowanceMs (8 ms):
									// yield kWaitMaxYieldIters (16) times, then sleep with doubling steps from
									// allowance/32 (250 us) up to allowance/4 (2 ms). Skip sleep_for when
									// remaining < kOsTimerMinSleepUs (1 ms) to avoid OS timer overshoot past deadline.
									const auto initSleepStep = waitAllowance / DelayBudget::kWaitBackoffInitDivisor;
									const auto maxSleepStep = waitAllowance / DelayBudget::kWaitBackoffMaxDivisor;
									const auto minSleep = std::chrono::microseconds(DelayBudget::kOsTimerMinSleepUs);
									auto sleepStep = initSleepStep;
									uint32_t waitIter = 0u;
									bool waitExitedByBreak = false;
									while (std::chrono::steady_clock::now() < waitDeadline)
									{
										if (lease.indicator != nullptr && lease.indicator->HandedOver())
										{
											out.bytes.clear();
											out.lanePending = true;
											out.declineReason = "p1_cpu: lane discontinuity handover";
											return false;
										}
										const VpSkeleton::SlotWord wWait = set->WordFor(req.seq);
										const uint64_t waitSeq = set->FrameOf(wWait);
										wDiag = wWait;
										diagSeq = waitSeq;
										if (waitSeq != req.seq)
										{
											waitExitedByBreak = true;
											break;
										}
										if (wWait.state == VpSkeleton::SlotState::Published ||
											wWait.state == VpSkeleton::SlotState::Sealed ||
											wWait.state == VpSkeleton::SlotState::Live ||
											wWait.state == VpSkeleton::SlotState::LiveLaneOwned)
										{
											out.bytes.clear();
											pr = VpSkeleton::ReadPublishedBytes(lease, VpSkeleton::kP1HalfLuma, req.seq, halfBytes,
												[&out](const uint8_t* bytes, size_t n) {
													out.bytes.assign(bytes, bytes + n);
												});
											if (lease.indicator != nullptr && lease.indicator->HandedOver())
											{
												out.bytes.clear();
												out.lanePending = true;
												out.declineReason = "p1_cpu: lane discontinuity handover";
												return false;
											}
											if (pr == VpSkeleton::PublishedRead::Copied && out.bytes.size() == halfBytes)
												return true;
											out.bytes.clear();
											waitExitedByBreak = true;
											break;
										}
										if (wWait.state != VpSkeleton::SlotState::Claimed &&
											wWait.state != VpSkeleton::SlotState::Writing)
										{
											waitExitedByBreak = true;
											break;
										}
										const auto now = std::chrono::steady_clock::now();
										if (now >= waitDeadline)
											break;
										const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(waitDeadline - now);
										if (remaining.count() <= 0)
											break;
										if (waitIter < DelayBudget::kWaitMaxYieldIters || remaining < minSleep)
										{
											SwitchToThread();
										}
										else
										{
											std::this_thread::sleep_for(sleepStep < remaining ? sleepStep : remaining);
											if (sleepStep < maxSleepStep)
												sleepStep = (sleepStep * 2 < maxSleepStep) ? (sleepStep * 2) : maxSleepStep;
										}
										++waitIter;
									}
									if (!waitExitedByBreak)
									{
										// Refresh snapshot after deadline exit so failure diagnostics never reflect stale pre-wait state.
										wDiag = set->WordFor(req.seq);
										diagSeq = set->FrameOf(wDiag);
										// M2: if the writer published right as the deadline expired, attempt one final read
										// (matching SkeletonAcquire.cpp) before declining as timed out / recycled.
										if (diagSeq == req.seq &&
											(wDiag.state == VpSkeleton::SlotState::Published ||
											 wDiag.state == VpSkeleton::SlotState::Sealed ||
											 wDiag.state == VpSkeleton::SlotState::Live ||
											 wDiag.state == VpSkeleton::SlotState::LiveLaneOwned))
										{
											out.bytes.clear();
											pr = VpSkeleton::ReadPublishedBytes(lease, VpSkeleton::kP1HalfLuma, req.seq, halfBytes,
												[&out](const uint8_t* bytes, size_t n) {
													out.bytes.assign(bytes, bytes + n);
												});
											if (lease.indicator != nullptr && lease.indicator->HandedOver())
											{
												out.bytes.clear();
												out.lanePending = true;
												out.declineReason = "p1_cpu: lane discontinuity handover";
												return false;
											}
											if (pr == VpSkeleton::PublishedRead::Copied && out.bytes.size() == halfBytes)
												return true;
											out.bytes.clear();
										}
										if (diagSeq == req.seq &&
											(wDiag.state == VpSkeleton::SlotState::Claimed ||
											 wDiag.state == VpSkeleton::SlotState::Writing))
										{
											waitTimedOut = true;
										}
									}
								}
								if (diagSeq == req.seq &&
									(wDiag.state == VpSkeleton::SlotState::Claimed ||
									 wDiag.state == VpSkeleton::SlotState::Writing))
								{
									out.lanePending = true;
									out.declineReason = waitTimedOut
										? "p1_cpu: lane wait timed out"
										: "p1_cpu: lane writing slot";
									return false;
								}
								if (diagSeq == req.seq &&
									(wDiag.state == VpSkeleton::SlotState::Rejected ||
									 wDiag.state == VpSkeleton::SlotState::RejectedLaneOwned))
								{
									out.lanePending = true;
									out.declineReason = "p1_cpu: lane slot rejected";
									return false;
								}
								out.lanePending = true;
								out.declineReason = "p1_cpu: lane slot recycled past frame";
								return false;
							}
							else if (cr == VpSkeleton::ClaimResult::TooEarly || cr == VpSkeleton::ClaimResult::ReleasePending)
							{
								// C5-SKREDS MUST-1 / design s9.4 a (matching AnalysisLane::RunAheadNow): the frame is
								// admitted by SkeletonMemo's ahead window but beyond the lane's current ring slots (no
								// lane worker can claim it yet either). Fall through to fill SkeletonMemo's own spot
								// (below) so MotionAhead::Producer receives P1 without skipping pairs, and both the lane
								// worker (SetWorkerAdopt -> CopyPublished) and the render seal (SetPublishedLookup ->
								// CopyPublished) adopt it later with zero duplicate U3 compute.
								publishIntoSlot = false;
							}
							else if (cr != VpSkeleton::ClaimResult::Claimed)
							{
								out.lanePending = true;
								out.declineReason = "p1_cpu: lane slot unavailable";
								return false;
							}
							else
							{
								publishIntoSlot = true;
							}
							if (publishIntoSlot)
							{
								if (!set->Writable(ticket))
								{
									set->Unclaim(ticket);
									out.lanePending = true;
									out.declineReason = "p1_cpu: lane slot pinned";
									return false;
								}
								VpSkeleton::Header scratch;
								VpSkeleton::LaneInputs pins;
							if (!lease.table->LaneAncestors(VpSkeleton::kP1HalfLuma, req.seq, scratch, pins, /*countWaits*/ false))
							{
								set->Unclaim(ticket);
								out.lanePending = true;
								out.declineReason = "p1_cpu: lane ancestors unavailable";
								return false;
							}
							VpSkeleton::Header& hdr = set->LaneHeader(ticket);
							hdr.ancestors = scratch.ancestors;
							hdr.ancestorCount = scratch.ancestorCount;
							hdr.chainReduced = scratch.chainReduced;
							hdr.reads = scratch.reads;
							hdr.honoured = lease.indicator ? lease.indicator->StampOf(req.seq) : VpIndicator::Stamp();
							hdr.costUs = 0;
							if (lease.indicator != nullptr && lease.indicator->HandedOver())
							{
								pins.Unpin();
								set->Unclaim(ticket);
								out.lanePending = true;
								out.declineReason = "p1_cpu: lane discontinuity handover";
								return false;
							}
							if (!set->StartWriting(ticket))
							{
								pins.Unpin();
								VpSkeleton::LaneTicket a = ticket;
								set->Abandon(a);
								out.bytes.clear();
								const VpSkeleton::PublishedRead prAfter = VpSkeleton::ReadPublishedBytes(
									lease, VpSkeleton::kP1HalfLuma, req.seq, halfBytes,
									[&out](const uint8_t* bytes, size_t n) {
										out.bytes.assign(bytes, bytes + n);
									});
								if (lease.indicator != nullptr && lease.indicator->HandedOver())
								{
									out.bytes.clear();
									out.lanePending = true;
									out.declineReason = "p1_cpu: lane discontinuity handover";
									return false;
								}
								if (prAfter == VpSkeleton::PublishedRead::Copied && out.bytes.size() == halfBytes)
									return true;
								out.bytes.clear();
								out.lanePending = true;
								out.declineReason = "p1_cpu: seal preempted slot";
								return false;
							}
							else
							{
								uint8_t* const ringDst = lease.bytes->Ring(size_t(ticket.slot));
								const ::ComputeOnce::FrameScope frameScope(
									static_cast<int64_t>(req.seq), "p1-cpu-fill", static_cast<int64_t>(req.id));
								if (!VpLaneProducts::ComputeHalfLuma(view, ringDst, halfBytes))
								{
									pins.Unpin();
									VpSkeleton::LaneTicket a = ticket;
									set->Abandon(a);
									out.declineReason = "p1_cpu: half-luma compute failed";
									return false;
								}
								if (lease.indicator != nullptr && lease.indicator->HandedOver())
								{
									pins.Unpin();
									VpSkeleton::LaneTicket a = ticket;
									set->Abandon(a);
									out.bytes.clear();
									out.lanePending = true;
									out.declineReason = "p1_cpu: lane discontinuity handover";
									return false;
								}
								out.bytes.assign(ringDst, ringDst + halfBytes);
								if (lease.indicator != nullptr && lease.indicator->HandedOver())
								{
									pins.Unpin();
									VpSkeleton::LaneTicket a = ticket;
									set->Abandon(a);
									out.bytes.clear();
									out.lanePending = true;
									out.declineReason = "p1_cpu: lane discontinuity handover";
									return false;
								}
								set->MarkRenderMade(req.seq);
								// Copy hdr.honoured BEFORE Publish()/pins.Unpin() releases slot ownership (prevents data race on slot reuse).
								const VpIndicator::Stamp honouredCopy = hdr.honoured;
								const VpIndicator::CounterMask p1CarryMask = hdr.reads & ~VpIndicator::Bit(VpIndicator::kGraph);
								const bool stampStillValid = lease.indicator == nullptr
									|| (!lease.indicator->HandedOver()
										&& !honouredCopy.ancient
										&& VpIndicator::SameFor(honouredCopy, lease.indicator->StampOf(req.seq), p1CarryMask));
								bool published = false;
								if (stampStillValid)
								{
									published = (set->Publish(ticket) == VpSkeleton::PublishResult::Published);
								}
								else
								{
									set->ClearRenderMade(req.seq);
									VpSkeleton::LaneTicket a = ticket;
									set->Abandon(a);
								}
								pins.Unpin();
								if (!published)
									set->ClearRenderMade(req.seq);
								if (lease.indicator != nullptr && lease.indicator->HandedOver())
								{
									if (published)
										set->ClearRenderMade(req.seq);
									out.bytes.clear();
									out.lanePending = true;
									out.declineReason = "p1_cpu: lane discontinuity handover";
									return false;
								}
								if (!stampStillValid)
								{
									out.bytes.clear();
									out.lanePending = true;
									out.declineReason = "p1_cpu: frame stamp changed before publish";
									return false;
								}
								if (!published)
								{
									// Live fill of a frame sealed/preempted during ComputeHalfLuma legitimately gets PublishResult::Late.
									// Re-validate the frame stamp before returning out.bytes so stale bytes fail closed while valid
									// live-filled bytes are returned without triggering a duplicate U3 recompute.
									const bool postStampValid = lease.indicator == nullptr
										|| (!lease.indicator->HandedOver()
											&& !honouredCopy.ancient
											&& VpIndicator::SameFor(honouredCopy, lease.indicator->StampOf(req.seq), p1CarryMask));
									if (!postStampValid)
									{
										out.bytes.clear();
										out.lanePending = true;
										out.declineReason = "p1_cpu: frame stamp changed after late publish";
										return false;
									}
								}
								if (published && leaseCarried && lease.indicator != nullptr
									&& !lease.indicator->HandedOver()
									&& !honouredCopy.ancient && !VpSkeleton::SlotBlocksCarriedWrite(*set, req.seq)
									&& VpIndicator::SameFor(honouredCopy, lease.indicator->StampOf(req.seq), p1CarryMask))
								{
									const_cast<VpSkeleton::CarriedCpuCache*>(leaseCarried.get())->Put(
										VpSkeleton::kP1HalfLuma, req.seq,
										std::make_shared<const std::vector<uint8_t>>(out.bytes),
										honouredCopy, p1CarryMask);
								}
								if (published && demand != nullptr)
									demand->NotifyPublished(req.host, VpSkeleton::kP1HalfLuma, req.seq);
								return true;
							}
							}
						}
						const VpIndicator::Stamp beforeNoLaneStamp =
							lease.indicator != nullptr ? lease.indicator->StampOf(req.seq) : VpIndicator::Stamp();
						const ::ComputeOnce::FrameScope frameScope(
							static_cast<int64_t>(req.seq), "p1-cpu-fill", static_cast<int64_t>(req.id));
						out.bytes.resize(halfBytes);
						if (!VpLaneProducts::ComputeHalfLuma(view, out.bytes.data(), out.bytes.size()))
						{
							out.bytes.clear();
							out.declineReason = "p1_cpu: half-luma compute failed";
							return false;
						}
						if (lease.indicator == nullptr && demand != nullptr)
							lease = demand->LeaseFor(req.host, VpSkeleton::kP1HalfLuma);
						if (lease.indicator != nullptr && lease.indicator->HandedOver())
						{
							out.bytes.clear();
							out.lanePending = true;
							out.declineReason = "p1_cpu: lane discontinuity handover";
							return false;
						}
						const VpSkeleton::SlotSet* const postSet =
							(lease.Owned() && lease.table != nullptr)
							? lease.table->Find(VpSkeleton::kP1HalfLuma)
							: nullptr;
						const std::shared_ptr<const VpSkeleton::CarriedCpuCache> postCarried =
							(lease.Owned() && lease.carried)
							? std::static_pointer_cast<const VpSkeleton::CarriedCpuCache>(lease.carried)
							: std::shared_ptr<const VpSkeleton::CarriedCpuCache>();
						if (postCarried && lease.indicator != nullptr && !beforeNoLaneStamp.ancient
							&& beforeNoLaneStamp.era != 0u
							&& (postSet == nullptr || !VpSkeleton::SlotBlocksCarriedWrite(*postSet, req.seq)))
						{
							const VpSkeleton::Node* const p1Node = lease.table ? lease.table->NodeOf(VpSkeleton::kP1HalfLuma) : nullptr;
							const VpIndicator::CounterMask p1CarryMask = p1Node
								? (p1Node->reads & ~VpIndicator::Bit(VpIndicator::kGraph))
								: VpIndicator::Bit(VpIndicator::kFull);
							const VpIndicator::Stamp afterNoLaneStamp = lease.indicator->StampOf(req.seq);
							if (!lease.indicator->HandedOver()
								&& VpIndicator::SameFor(beforeNoLaneStamp, afterNoLaneStamp, p1CarryMask))
							{
								const_cast<VpSkeleton::CarriedCpuCache*>(postCarried.get())->Put(
									VpSkeleton::kP1HalfLuma, req.seq,
									std::make_shared<const std::vector<uint8_t>>(out.bytes),
									beforeNoLaneStamp, p1CarryMask);
							}
						}
						return true;
					};
					return fill;
				}

				void SyncRegistration(Skeleton::IExternalDemand* demand)
				{
					// Lock order: regMutex_ -> mutex_ (brief leaf read) -> unlock mutex_ -> demand calls.
					// Fill lambda takes only leaf mutex_ (never regMutex_), so zero deadlock or stale-depth race.
					std::lock_guard<std::mutex> regLock(regMutex_);
					if (shutdown_.load(std::memory_order_acquire))
						return;
					uint16_t wantDepth = 0;
					{
						std::lock_guard<std::mutex> lock(mutex_);
						if (shutdown_.load(std::memory_order_acquire))
							return;
						wantDepth = DesiredDepthLocked();
						desiredDepth_ = wantDepth;
					}
					const bool ok = registered_.load(std::memory_order_acquire);
					if (ok && regDepth_ == wantDepth)
						return;
					if (demand == nullptr)
						demand = static_cast<Skeleton::IExternalDemand*>(
							Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
					if (demand == nullptr)
						return;
					// S1-H2: atomic in-place ReplaceOwnerFill when already registered (zero unregistered NoOwnerFill gap).
					const VpSkeleton::SkeletonMemo::Registration r = ok
						? demand->ReplaceOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Cpu, kP1CpuUnit, MakeOwnerFill(wantDepth))
						: demand->RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Cpu, kP1CpuUnit, MakeOwnerFill(wantDepth));
					const bool now = r == VpSkeleton::SkeletonMemo::Registration::Registered
						|| r == VpSkeleton::SkeletonMemo::Registration::Replaced;
					if (now)
					{
						regDepth_ = wantDepth;
						registered_.store(true, std::memory_order_release);
					}
					else if (!ok)
					{
						regDepth_ = uint16_t(0);
						registered_.store(false, std::memory_order_release);
					}
				}

				std::atomic<bool> shutdown_{ false };
				std::atomic<uint64_t> dv12Fallbacks_{ 0 };
				std::atomic<bool> forceDv12FallbackForTest_{ false };

				mutable std::mutex mutex_;   // leaf mutex: protects hosts_ and desiredDepth_ only
				std::vector<HostEntry> hosts_;
				uint16_t desiredDepth_ = 0;

				std::mutex regMutex_;        // serializes Skeleton IExternalDemand Register/Replace calls
				uint16_t regDepth_ = 0;
				std::atomic<bool> registered_{ false };
			};

			// S1-M3: lifetime-safe global slot holding a shared_ptr<P1CpuState> so callers snapshot a strong
			// handle before operating and concurrent teardown (ResetModulesForTesting / Shutdown) can never UAF.
			struct P1CpuSlot
			{
				std::mutex mutex;
				std::shared_ptr<P1CpuState> active;
			};

			P1CpuSlot& GlobalP1CpuSlot()
			{
				static P1CpuSlot slot;
				return slot;
			}

			std::shared_ptr<P1CpuState> SnapshotP1CpuState()
			{
				std::lock_guard<std::mutex> lock(GlobalP1CpuSlot().mutex);
				return GlobalP1CpuSlot().active;
			}

			class P1CpuModule : public Hub::ISkeletonModule
			{
			public:
				explicit P1CpuModule(std::shared_ptr<P1CpuState> state) : state_(std::move(state)) {}

				~P1CpuModule() override
				{
					{
						std::lock_guard<std::mutex> lock(GlobalP1CpuSlot().mutex);
						if (GlobalP1CpuSlot().active == state_)
							GlobalP1CpuSlot().active.reset();
					}
					if (state_)
						state_->Shutdown();
				}

				const char* Name() const override { return "input.source_analysis.p1_cpu"; }

				void OnLifecycle(RE::LifecycleFacts& f) override
				{
					if (f.host && state_ && (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown
						|| (f.kind == RE::Lifecycle::SettingsApplied && f.code != 0)))
						state_->Forget(f.host);
				}

				bool OnFrame(RE::FrameContext& c) override
				{
					if (c.phase != RE::FramePhase::Entrance || c.host == nullptr || !state_)
						return false;
					state_->OnEntrance(c.host);
					return false;
				}

				void OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& lines,
					const char*, const char*) override
				{
					if (kind != RE::StatusKind::Fallbacks || !state_)
						return;
					if (ctx.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
						return;
					const uint64_t n = state_->Dv12Fallbacks(ctx.host);
					if (n != 0)
					{
						lines.push_back("p1_cpu: DV 12-bit tap refused (ShareViewOf12 failed or msbShift mismatch); declined fill ("
							+ std::to_string(n) + " fill(s))");
					}
				}

			private:
				std::shared_ptr<P1CpuState> state_;
			};
		}

		void RegisterP1CpuModule()
		{
			std::shared_ptr<P1CpuState> state = std::make_shared<P1CpuState>();
			{
				std::lock_guard<std::mutex> lock(GlobalP1CpuSlot().mutex);
				if (GlobalP1CpuSlot().active != nullptr)
					return;
				GlobalP1CpuSlot().active = state;
			}
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new P1CpuModule(std::move(state))));
		}

		void NoteP1CpuDemand(const void* host, bool active)
		{
			const std::shared_ptr<P1CpuState> state = SnapshotP1CpuState();
			if (!state || host == nullptr)
				return;
			state->NoteDemand(host, active);
		}

		void OfferP1CpuSource(const void* host, uint64_t seq, const VpvAnalysisLumaSource& source)
		{
			const std::shared_ptr<P1CpuState> state = SnapshotP1CpuState();
			if (!state || host == nullptr)
				return;
			state->OfferSource(host, seq, source);
		}

		void SetForceDv12FallbackForTesting(bool force)
		{
			const std::shared_ptr<P1CpuState> state = SnapshotP1CpuState();
			if (!state)
				return;
			state->SetForceDv12FallbackForTesting(force);
		}
	}
}
