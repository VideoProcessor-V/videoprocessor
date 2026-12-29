// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// SkeletonModule Sections 10-12: Engine Feed, Ingress/Queue & Frame Phases (OnFrame/Begin/AfterRender)
#include <pch.h>
#include "SkeletonModuleInternal.h"

namespace Vpv
{
	namespace Skeleton
	{
		// 10. Engine Feed Execution (FeedEngine & PublishEngineSlots)
		// =========================================================================

		// Render thread. AfterRender (retryOnly = false): takes the engine's newest verified field and publishes its slots; Begin and AfterRender
		// both retry a field whose input slots were not there yet. Validity is the engine's own facade: the field's stamp (MotionValidity::StampAt),
		// FieldEra (a restart of the numbering forgets what was pending) and PairSpansSlip (a pair that spans a slip is not published).
		void SkeletonModule::FeedEngine(HostState& st, bool retryOnly)
		{
			if (!st.feedNeeded)
				return;
			const std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
			if (!b)
				return;
			VpMotion::IVectorEngine* nextEngine = engineProvider_ ? engineProvider_(st.host) : (st.engine ? st.engine : DefaultEngine(st.host));
			if (nextEngine != st.engine)
			{
				const std::shared_ptr<P2LaneFeed> prevFeed = std::atomic_load(&st.p2Feed);
				if (prevFeed && st.engine != nullptr)
					st.engine->SetP2PublishSink(nullptr);   // uninstall sink BEFORE releasing p2Feed or swapping engine
				std::atomic_store(&st.p2Feed, std::shared_ptr<P2LaneFeed>());
				if (st.engine != nullptr && st.fitWantedPushed)
				{
					st.engine->SetCameraFitWanted(false);
					st.fitWantedPushed = false;
				}
				st.engine = nextEngine;
			}
			VpMotion::IVectorEngine* e = st.engine;
			if (!e)
			{
				if (!retryOnly)
					++st.feed.noEngine;
				return;
			}
			// Y1b: the P2 publish sink, once the graph holds P2. The engine calls it on its producer's worker as each pair lands; pairs it had to
			// park (inputs / ring not ready) are retried here, at Begin and AfterRender, with zero render-thread wait.
			std::shared_ptr<P2LaneFeed> feed = std::atomic_load(&st.p2Feed);
			if (!feed)
			{
				const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State();
				if (ls && ls->graph.valid && ls->table && ls->table->Find(VpSkeleton::kP2VectorPair))
				{
					const std::weak_ptr<HostState> weak = LaneStateOf(st.host);
					feed = std::make_shared<P2LaneFeed>(
						[weak]() {
							const std::shared_ptr<HostState> s = weak.lock();
							const std::shared_ptr<Bundle> cur = s ? std::atomic_load(&s->bundle) : nullptr;
							if (!cur)
								return VpSkeleton::LaneLease();
							VpSkeleton::LaneLease l = cur->lane.Lease(VpSkeleton::kP2VectorPair);
							if (!l.table || !l.table->Find(VpSkeleton::kP2VectorPair))
								return VpSkeleton::LaneLease();
							return l;
						},
						[e]() { return e->P2SlotGeneration(); });
					std::atomic_store(&st.p2Feed, feed);
					e->SetP2PublishSink([feed](const VpMotion::P2Published& p) { feed->Offer(p); });
				}
			}
			if (feed)
				feed->Drain();
			const uint64_t era = e->FieldEra();
			if (!st.feedHadEra || era != st.feedEra)
			{
				if (st.feedHadEra)
					++st.feed.eraResets;
				st.feedHadEra = true;
				st.feedEra = era;
				st.feedLastEngineSeq = 0;   // the numbering restarted: what was pending belongs to the old era
				st.feedRingCount = 0;
			}
			// Y1b / Z3 (N#5): query ALL valid engine field entries via AheadFieldSeqs (falling back to LatestVerifiedFieldSeq when
			// AheadFieldSeqs returns 0, e.g. fakes that do not override AheadFieldSeqs) and enqueue every unseen entry ascending.
			{
				uint64_t seqs[kFeedPendingRing] = {};
				size_t seqCount = e->AheadFieldSeqs(seqs, kFeedPendingRing);
				if (seqCount > kFeedPendingRing)
					seqCount = kFeedPendingRing;
				if (seqCount == 0)
				{
					const uint64_t latest = e->LatestVerifiedFieldSeq();
					if (latest != 0)
						seqs[seqCount++] = latest;
				}
				else if (seqCount > 1)
				{
					// S6-L2: sort ascending so out-of-order AheadFieldSeqs never advances feedLastEngineSeq past lower unseen seqs.
					std::sort(seqs, seqs + seqCount);
				}
				for (size_t idx = 0; idx < seqCount; ++idx)
				{
					const uint64_t s = seqs[idx];
					if (s == 0 || s <= st.feedLastEngineSeq)
						continue;
					bool queued = false;
					for (size_t i = 0; i < st.feedRingCount; ++i)
						queued = queued || st.feedRing[i].seq == s;
					if (queued)
						continue;
					VpMotion::VerifiedField f;
					if (!e->FieldOf(s, f))
					{
						++st.feed.noField;
						st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, s);
					}
					else if (e->PairSpansSlip(f.pairFrom, f.pairTo))
					{
						++st.feed.slip;   // a pair across a gap / resync: no field of it is published, its readers fall back
						st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, s);
					}
					else
					{
						EngineFieldFacts ff;
						ff.seq = s;
						ff.pairFrom = f.pairFrom;
						ff.pairTo = f.pairTo;
						ff.era = era;
						ff.gridW = f.gridW;
						ff.gridH = f.gridH;
						ff.blockSize = f.blockSize;
						ff.scaleToSourcePx = f.scaleToSourcePx;
						ff.stamp = f.stamp;
						VpMotion::GlobalVec g;
						if (ReadEngineGlobal(*e, s, g))
						{
							ff.globalValid = true;
							ff.globalX = g.x;
							ff.globalY = g.y;
						}
						if (st.feedRingCount == kFeedPendingRing)
						{
							// The oldest field goes (it never published): counted, and the numbering moves past it.
							++st.feed.overwritten;
							st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, st.feedRing[0].seq);
							for (size_t i = 1; i < st.feedRingCount; ++i)
								st.feedRing[i - 1] = st.feedRing[i];
							--st.feedRingCount;
						}
						HostState::FeedPendingEntry& slot = st.feedRing[st.feedRingCount++];
						slot = HostState::FeedPendingEntry();
						slot.seq = s;
						slot.facts = ff;
					}
				}
			}
			// Oldest first; a field that cannot finish yet holds the newer ones back (published ascending) until it is done or given up.
			while (st.feedRingCount != 0)
			{
				HostState::FeedPendingEntry& head = st.feedRing[0];
				++head.attempts;
				unsigned mask = head.mask;
				const bool all = PublishEngineSlots(st, *b, head.facts, mask);
				head.mask = mask;
				if (all)
				{
					st.facts[static_cast<size_t>(head.seq % kFactsRing)] = head.facts;
					++st.feed.published;
					st.feed.lastSeq = head.seq;
					st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, head.seq);
				}
				else if (head.attempts >= kFeedRetries)
				{
					++st.feed.abandoned;
					st.feedLastEngineSeq = (std::max)(st.feedLastEngineSeq, head.seq);
				}
				else
					break;
				for (size_t i = 1; i < st.feedRingCount; ++i)
					st.feedRing[i - 1] = st.feedRing[i];
				--st.feedRingCount;
			}
		}

		// Publishes the P2 / P2m / P3 slots of facts.seq that the graph holds and that are not done yet (bits of doneMask), in topological order.
		// True when every one is done (published, or nothing more can be done for it).
		bool SkeletonModule::PublishEngineSlots(HostState& st, Bundle& b, EngineFieldFacts& facts, unsigned& doneMask)
		{
			const std::shared_ptr<VpSkeleton::LaneState> ls = b.lane.State();
			if (!ls || !ls->graph.valid || !ls->table)
				return false;
			VpSkeleton::SlotTable& table = *ls->table;
			const uint64_t seq = facts.seq;
			bool all = true;
			for (size_t i = 0; i < table.Count(); ++i)
			{
				const VpSkeleton::Node& n = table.NodeAt(i);
				unsigned bit = 0;
				if (n.id == VpSkeleton::kP2VectorPair)
					bit = 1;
				else if (n.id == VpSkeleton::kP2mMatcherPair)
					bit = 2;
				else if (n.id == VpSkeleton::kP3AnalysisField)
					bit = 4;
				else
					continue;
				if ((doneMask & bit) != 0)
					continue;
				VpSkeleton::SlotSet& set = table.At(i);
				// Y1b: P2 is SKIP-IF-PRESENT. The publish sink (P2LaneFeed) makes the slot as the pair lands, whether or not the pair's global is
				// usable (that is a FACT, EngineFieldFacts::globalValid, never a gate); a slot that already holds content is not claimed again.
				// Uses TryLockClaim() so the render thread NEVER stalls waiting on the BACK thread (if busy, counted in renderTryBusy and retried).
				// Without a sink pair (no sink, or the pair never landed) this path still publishes P2 itself when the producer made a usable global.
				std::shared_ptr<P2LaneFeed> p2FeedKeep;
				std::unique_lock<std::mutex> p2Claim;
				if (n.id == VpSkeleton::kP2VectorPair)
				{
					p2FeedKeep = std::atomic_load(&st.p2Feed);
					if (p2FeedKeep)
					{
						p2Claim = p2FeedKeep->TryLockClaim();
						if (!p2Claim.owns_lock())
						{
							all = false;
							continue;
						}
					}
					if (set.HonouredOf(seq, nullptr))
					{
						facts.p2Published = true;
						doneMask |= bit;
						continue;
					}
					if (!facts.globalValid)
					{
						doneMask |= bit;   // the NVOF producer made no pair for this frame: the slot stays empty (its readers fall back)
						continue;
					}
				}
				// The inputs are pinned BEFORE the claim (into a scratch header): a claim that is then abandoned leaves the slot Abandoned for
				// this frame, and the retry would find it Stale (a lost frame, counted as a claim failure: the engine feed's retry for
				// missing inputs could never succeed once a first attempt had claimed). Nothing is claimed while an input is missing.
				VpAncestry::Header scratch;
				VpSkeleton::LaneInputs pins;
				if (!table.LaneAncestors(n.id, seq, scratch, pins))
				{
					++st.feed.ancestorsMissing;   // an input (P1, P2m) is not published yet: retried at the next Begin / AfterRender
					all = false;
					continue;
				}
				VpSkeleton::LaneTicket ticket;
				const VpSkeleton::ClaimResult cr = set.Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &ticket);
				if (cr == VpSkeleton::ClaimResult::TooEarly || cr == VpSkeleton::ClaimResult::ReleasePending)
				{
					pins.Unpin();
					all = false;   // the ring has not reached this frame yet: try again
					continue;
				}
				if (cr != VpSkeleton::ClaimResult::Claimed)
				{
					pins.Unpin();
					++st.feed.claimFailed;   // Stale / out of range: the frame already left the ring (or is published)
					doneMask |= bit;
					continue;
				}
				if (!set.StartWriting(ticket))
				{
					pins.Unpin();
					set.Abandon(ticket);
					++st.feed.claimFailed;
					doneMask |= bit;
					continue;
				}
				VpAncestry::Header& hdr = set.LaneHeader(ticket);
				hdr.ancestors = scratch.ancestors;
				hdr.ancestorCount = scratch.ancestorCount;
				hdr.chainReduced = scratch.chainReduced;
				hdr.reads = scratch.reads;
				hdr.honoured = facts.stamp;   // the stamp the engine made the field under; the seal of the frame compares it with StampOf(seq)
				const VpSkeleton::PublishResult pr = set.Publish(ticket);
				pins.Unpin();
				doneMask |= bit;
				if (pr == VpSkeleton::PublishResult::Published)
				{
					facts.p2Published = facts.p2Published || bit == 1;
					facts.p2mPublished = facts.p2mPublished || bit == 2;
					facts.p3Published = facts.p3Published || bit == 4;
				}
				else
					++st.feed.claimFailed;
			}
			return all;
		}


		void SkeletonModule::NotifyPublished(const void* host, VpSkeleton::ProductId product, uint64_t seq)
		{
			if (!publishedBroker_)
				return;
			publishedBroker_->Notify(host, product, seq,
				[this](const void* h, VpSkeleton::ProductId pid, uint64_t pseq, const char* what) {
					if (const std::shared_ptr<HostState> st = LaneStateOf(h))
					{
						if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
						{
							b->lane.NotePublishedSinkException(pid, pseq, what);
							return;
						}
					}
					try
					{
						DebugLog::Log("Skeleton: published-signal callback threw (product=%u, seq=%llu): %s",
							static_cast<unsigned>(pid),
							static_cast<unsigned long long>(pseq),
							(what != nullptr && what[0] != '\0') ? what : "unknown exception");
					}
					catch (...)
					{
					}
				});
		}

		// =========================================================================

		// 11. Capture/Queue Ingress, Memo Epoch/Discard & Queue-Window Derivation
		// =========================================================================
		// (capture / queue threads)
		void SkeletonModule::OnIngress(RE::IngressContext& c)
		{
			if (!c.host || c.fromFile || c.seq <= 0 || c.frameCounter <= 0)
				return;
			if (Hub::ExtensionHub::Instance().OriginalPathway(c.host) || RecordedPathway(c.host) == 1)
				return;
			VpSkeleton::SceneRecordReader::RecordCaptureSequence(
				c.host, static_cast<uint64_t>(c.frameCounter), c.timestamp, static_cast<uint64_t>(c.seq));
		}

		void SkeletonModule::OnQueue(const RE::QueueFacts& f)
		{
			// CB-C-6: as OnIngress, the Original pathway runs none of this (no registry / capture-sequence clears, no memo epoch).
			if (f.host && (Hub::ExtensionHub::Instance().OriginalPathway(f.host) || RecordedPathway(f.host) == 1))
				return;
			if (f.host && f.kind != RE::QueueEvent::Drop && f.kind != RE::QueueEvent::BacklogFlush)
			{
				VpSkeleton::SceneRecordReader::ClearCaptureSequences(f.host);
				VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(f.host);
			}
			// QKP B (design s3 / amendment M5): the memo's epoch moves AT the call (any thread, coalesced per Begin interval); a Drop discards
			// its frames' spots. BacklogFlush is a timing restart, not a generation: nothing is released. Memo-only hosts included.
			const std::shared_ptr<HostRecord> rec = records_.Find(f.host);
			if (const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr)
			{
				const bool isDiscontinuity = (f.kind != RE::QueueEvent::Drop && f.kind != RE::QueueEvent::BacklogFlush);
				const std::shared_ptr<HostState> hst = isDiscontinuity ? std::atomic_load(&rec->lane) : std::shared_ptr<HostState>();
				// Bracket BumpEpoch + bundle/pendingCarryBundle clears inside [queueDiscontinuityGen++, queueDiscontinuityDone++]
				// so neither StopBundle nor Begin can ever observe the bumped memo Epoch() while gen == done.
				if (hst)
					hst->queueDiscontinuityGen.fetch_add(1u, std::memory_order_acq_rel);
				using IC = VpSkeleton::SkeletonMemo::InvalidateCause;
				switch (f.kind)
				{
				case RE::QueueEvent::Reset: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::Reset); break;
				case RE::QueueEvent::LiveQueueReset: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::LiveQueueReset); break;
				case RE::QueueEvent::Flush: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::Flush); break;
				case RE::QueueEvent::Discontinuity: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::Discontinuity); break;
				case RE::QueueEvent::Gap: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::Gap); break;
				case RE::QueueEvent::FormatChange: mhq->activeMemoSealSeq.store(0, std::memory_order_release); mhq->memo->BumpEpoch(IC::FormatChange); break;
				case RE::QueueEvent::Drop:
					if (f.seq > 0 && f.frames != 0)
					{
						const uint64_t survivor = static_cast<uint64_t>(f.seq);
						const uint64_t n = (std::min<uint64_t>)(f.frames, survivor);
						if (n > kMaxDropsPerEvent)
							mhq->dropsLost.fetch_add(n - kMaxDropsPerEvent, std::memory_order_relaxed);
						for (uint64_t i = 0; i < n && i < kMaxDropsPerEvent; ++i)
							mhq->memo->DiscardDropped(survivor - n + i);
					}
					break;
				case RE::QueueEvent::BacklogFlush: break;
				}
				// P13 source ring: the epoch AT the fact (any thread), so the next Feed flushes the ring even before the next Begin's
				// window publish. Not the board: it has one writer (Begin).
				if (isDiscontinuity)
				{
					// POD1-H3: clear monotonic presented tracking on discontinuity/epoch bump so restarts never collapse QueueWindow.
					mhq->lastPresentedSeq.store(0, std::memory_order_release);
					mhq->resetPresentLag.store(true, std::memory_order_release);
					if (hst)
					{
						std::atomic_thread_fence(std::memory_order_seq_cst);   // Dekker ordering against Begin's atomic_store(bundle) -> Epoch() and StopBundle -> queueDiscontinuityGen
						if (const std::shared_ptr<Bundle> qb = std::atomic_load(&hst->bundle))
							qb->lane.ClearCarried();
						hst->pendingCarryEpoch.store(0u, std::memory_order_release);
						hst->pendingCarryDiscGen.store(0u, std::memory_order_release);
						if (const std::shared_ptr<Bundle> pb = std::atomic_exchange(&hst->pendingCarryBundle, std::shared_ptr<Bundle>()))
							pb->lane.ClearCarried();
						hst->queueDiscontinuityDone.fetch_add(1u, std::memory_order_release);
						hst->resetSparePending.store(true, std::memory_order_release);
						hst->resetActiveRenderSeqPending.store(true, std::memory_order_release);
						if (f.kind == RE::QueueEvent::Gap && f.dropListOverflow)
						{
							std::lock_guard<std::mutex> dropLock(hst->dropMutex);
							hst->resetLaneRingPending.store(true, std::memory_order_release);
							hst->drops.clear();
						}
						if (f.kind == RE::QueueEvent::Flush)
						{
							std::lock_guard<std::mutex> runLock(hst->sceneRunMutex);
							for (size_t ri = 0; ri < kSceneRunRing; ++ri)
							{
								hst->sceneRuns[ri] = HostState::SceneRunEntry();
								hst->sceneRunsAhead[ri] = HostState::SceneRunEntry();
							}
						}
						if (const std::shared_ptr<FaceMask::Producer> fp = std::atomic_load(&hst->face))
							fp->Reset();
					}
					if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(f.host))
						capture->sourceRing.OnQueueFact(mhq->memo->Epoch());
					else if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(f.host))
					{
						if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
							ring->OnQueueFact(mhq->memo->Epoch());
					}
				}
			}
			if (f.kind != RE::QueueEvent::Drop || f.seq <= 0 || f.frames == 0)
				return;
			const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			if (!st || !st->active.load(std::memory_order_acquire))
				return;
			// The call sites pass the sequence that SURVIVED the drop and the number of frames dropped
			// before it: the dropped frames are [seq - frames, seq).
			const uint64_t survivor = static_cast<uint64_t>(f.seq);
			const uint64_t count = (std::min<uint64_t>)(f.frames, survivor);
			std::lock_guard<std::mutex> lock(st->dropMutex);
			if (st->resetLaneRingPending.load(std::memory_order_acquire))
				return;
			// ASSUMPTION (backlog-flush call site): the frames dropped before the survivor carry consecutive
			// sequences. Counted and shown (dropsInferred); a hole would discard the wrong slot, never a wrong product.
			st->dropsInferred.fetch_add(count, std::memory_order_relaxed);
			if (count > kMaxDropsPerEvent)
				st->dropsLost.fetch_add(count - kMaxDropsPerEvent, std::memory_order_relaxed);
			for (uint64_t i = 0; i < count && i < kMaxDropsPerEvent; ++i)
			{
				if (st->drops.size() >= kDropQueue)
					st->dropsLost.fetch_add(1, std::memory_order_relaxed);
				else
					st->drops.push_back(survivor - count + i);
			}
		}

		// QKP B (design s2): the queue window of this Begin, derived from the fed terms (R, L, W module-wide snapshot; P = the highest of the
		// lead window of presented lag; H = the owner fills' declared history, plus the lane graph's lag edges once the lane reports them),
		// handed to the memo BEFORE its seal and published to the board. Render thread, with or without the lane. A term nobody fed stays
		// unwired (named by Ctrl+Alt+D), never a default.
		void SkeletonModule::DeriveMemoWindow(const void* host, const std::shared_ptr<MemoHost>& mh, uint64_t seq, const std::shared_ptr<HostState>& st, bool sampleTiming)
		{
			if (!mh || !mh->memo)
				return;
			const std::shared_ptr<VpSkeleton::SkeletonMemo>& memo = mh->memo;
			const uint64_t now = nowUs_();
			// The period for the stale test of the render-ahead term: the Begin interval of this host (memo-only hosts have no lane period).
			if (sampleTiming)
			{
				const uint64_t lastBegin = mh->lastBeginUs.exchange(now, std::memory_order_relaxed);
				if (lastBegin != 0 && now > lastBegin && now - lastBegin <= 1000000u)
				{
					const uint64_t prev = mh->periodUs.load(std::memory_order_relaxed);
					mh->periodUs.store(prev != 0 ? (prev * 9u + (now - lastBegin)) / 10u : now - lastBegin, std::memory_order_relaxed);
				}
			}
			if (!(st && st->active.load(std::memory_order_acquire)) && (CurrentQueue(host).wired & QueueShape::kRenderAhead) != 0)
			{
				const uint64_t last = mh->lastQueueDepthUs.load(std::memory_order_relaxed);
				const uint64_t period = mh->periodUs.load(std::memory_order_relaxed);
				if (last != 0 && period != 0 && now > last + 8u * period)
					UnpublishRenderAhead(host);   // the plan stopped: the term is unwired (named), never an old number
			}
			const QueueShape q = CurrentQueue(host);
			VpSkeleton::QueueWindowTerms t;
			if (q.wired & QueueShape::kRenderAhead) { t.renderAhead = uint16_t(CappedRenderAhead(q.renderAhead)); t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kRenderAhead); }
			if (q.wired & QueueShape::kLaneLead) { t.laneLead = uint16_t((std::min<unsigned>)(q.laneLead, LaneLeadCap(q.renderAhead))); t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kLaneLead); }
			if (q.wired & QueueShape::kLookAhead) { t.lookAheadWalk = q.lookAheadWalk; t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kLookAhead); }
			// POD1-H3: reset presented tracking on epoch bump / Clear / backward sequence restart.
			const bool seqRestart = (mh->lastBeginSeq != 0 && seq != 0 && seq < mh->lastBeginSeq);
			if (mh->resetPresentLag.exchange(false, std::memory_order_acq_rel) || seqRestart)
			{
				mh->presentLag.Reset();
				if (seqRestart)
				{
					mh->lastPresentedSeq.store(0, std::memory_order_release);
					memo->ResetPresented();
				}
			}
			if (seq != 0)
				mh->lastBeginSeq = seq;
			const uint64_t presented = mh->lastPresentedSeq.load(std::memory_order_acquire);
			if (presented != 0)
			{
				mh->presentLag.Sample(now, uint16_t(seq > presented ? (std::min<uint64_t>)(seq - presented, 255u) : 0u));
				t.presentLag = mh->presentLag.Value(now);
				t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kPresentLag);
			}
			// BASIS (R14-67): H and the ahead need count CPU AND GPU fills, views included: the window is about frames any reader may still
			// hold or compute ahead, whatever the form. The VRAM view (GPU allocating fills only, views excluded) stays in GpuNeedLevels, a different
			// question that must not be mixed into these terms.
			// H: wired, from the lane graph's input lag edges once the lane hands its graph here (TODO 102b QKP-B-LANE-GRAPH-H). Until then H
			// is 0 because those lag edges are NOT FED, not a measurement of zero (per-owner history is kept by the memo, below).
			// The owner fills' declared reader lag (DeclaredFillHistory) is NOT folded in: the memo already keeps each owner's spots by ITS
			// declared history (Entry::keep, EdgeLocked(seal, keep), ReleasedForOwnerLocked; P16-LATCH-EVIDENCE), and one owner's lag in the
			// memo-wide H would hold every other product's frames too (P16 kCodingEvidence, keepFrames = Monitor::kLatencyFrames = 6, is
			// registered in every skeleton: no frame of a keep-0 product would leave before seal - 6; L-CORE: released at the next seal).
			t.history = VpSkeleton::HistoryTermOf(nullptr, 0u);
			t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kHistory);
			// The active ahead consumers' declared needs (L-CORE accessor + external consumer ahead demands);
			// none declared = fed, no consumer (aheadCompute 0 / NoConsumer).
			// K#10: fast lock-free zero-alloc path when neither owner fills nor external consumers declare an ahead depth.
			const bool hasMemoAhead = memo->HasAheadDemands();
			const bool hasExternalAhead = externalAheadCount_.load(std::memory_order_acquire) != 0u;
			const std::shared_ptr<Bundle> bGap = (st && st->active.load(std::memory_order_acquire)
				&& st->settings.TapRingWanted() && t.laneLead > 0u)
				? std::atomic_load(&st->bundle) : std::shared_ptr<Bundle>();
			const bool hasGpuGapTapAhead = bGap && bGap->wiring.gapAhead;
			if (!hasMemoAhead && !hasExternalAhead && !hasGpuGapTapAhead)
			{
				t.aheadNeed = 0;
				t.aheadNeedBy = "";
				t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kAheadNeed);
			}
			else
			{
				std::vector<VpSkeleton::AheadDemand> demands;
				if (hasMemoAhead)
				{
					for (const VpSkeleton::SkeletonMemo::AheadDemand& d : memo->ActiveAheadDemands())
					{
						VpSkeleton::AheadDemand ad;
						ad.need = d.depth;
						// GF-P1 AHEAD-DECL call site (GF-P2b): the requester's name (OwnerFill::aheadBy, a static string) reaches the window's existing
						// ceiling notice ("ahead compute 6 (by X; ceiling 6)"); an unnamed request keeps the form wording.
						ad.consumer = d.by != nullptr ? d.by : (d.form != 0 ? "owner fill (GPU)" : "owner fill (CPU)");
						demands.push_back(ad);
					}
				}
				if (hasExternalAhead)
					CollectExternalAheadDemands(host, demands);
				if (hasGpuGapTapAhead)
				{
					VpSkeleton::AheadDemand ad;
					ad.need = t.laneLead;
					ad.consumer = "skeleton GPU gap tap";
					demands.push_back(ad);
				}
				VpSkeleton::SetAheadConsumers(t, demands);
			}
			const uint16_t prevAhead = memo->Window().aheadCompute;
			const VpSkeleton::QueueWindow w = VpSkeleton::DeriveWindow(t, seq, memo->Epoch());
			memo->SetWindow(w);
			mh->board.Publish(w);
			if (w.aheadCompute != prevAhead)
			{
				const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : std::shared_ptr<Bundle>();
				if (b)
				{
					bool memoGranted = false;
					uint64_t memoBudget = 0;
					if (const std::shared_ptr<const VpSkeleton::GovernorPlan> gp = b->lane.CurrentGovernorPlan())
						if (const VpSkeleton::UserGrant* g = gp->Find(uint16_t(VpSkeleton::kUserSkeletonMemo)))
						{
							memoGranted = g->bytes > 0;
							memoBudget = g->bytes;
						}
					VpSkeleton::AheadNeed an = memo->MakeAheadNeed(w);
					an.grantBytes = memoGranted ? memoBudget : 0u;
					memo->SetAheadPlan(VpSkeleton::PlanAheadLadder(an));
				}
				else if (mh->planned)
				{
					VpSkeleton::AheadNeed an = memo->MakeAheadNeed(w);
					an.grantBytes = mh->grant.granted ? mh->grant.bytes : 0u;
					memo->SetAheadPlan(VpSkeleton::PlanAheadLadder(an));
				}
			}
			// P10 D5: the P13 ring's capacity and key epoch are DERIVED from this window (SourceRing::Update reads its own board).
			if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host))
				capture->sourceRing.Board().Publish(w);
			else if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host))
			{
				if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
					ring->Board().Publish(w);
			}
			const bool isOrig = Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host);
			SyncChromaAheadDemand(host, memo.get(), isOrig);
		}


		const VpSkeleton::QueueWindowBoard* SkeletonModule::WindowBoardOf(const void* host) const
		{
			const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
			return mh ? &mh->board : nullptr;   // valid while the host's memo table entry lives (render-thread / test use)
		}

		// =========================================================================

		// 12. Frame Phases (OnFrame, OnAfterPresent, OnCollectAhead, Begin, AfterRender)
		// =========================================================================
		// (render thread)
		bool SkeletonModule::OnFrame(RE::FrameContext& c)
		{
			if (c.phase == RE::FramePhase::CollectAhead)
			{
				// P5a's CollectAhead call site: the input queue's size is the lane lead (frames queued ahead of the render). Inert off.
				if (c.phaseData != nullptr)
				{
					const RE::QueueView& view = *static_cast<const RE::QueueView*>(c.phaseData);
					const std::shared_ptr<HostRecord> rec = records_.Find(c.host);
					const std::shared_ptr<HostState> q = rec ? std::atomic_load(&rec->lane) : nullptr;
					if (q && q->active.load(std::memory_order_acquire))
						OnCollectAhead(*q, view);
					else if (const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr)
					{
						// QKP B: a memo-only host delivers the lane lead term too (its window needs L).
						const uint8_t size = view.size > 255u ? uint8_t(255) : uint8_t(view.size);
						PublishLaneLead(c.host, double(LowestLeadSample(mhq->leadMutex, mhq->leadWindow, nowUs_(), size)));
						if (view.plannedAheadKnown)
							PublishPlannedAhead(c.host, view.plannedAhead);
					}
					// Pre-Begin initial window publication (render thread — single writer with Begin/DeriveMemoWindow):
					// MotionAhead::CollectQueueAhead raises CollectAhead and immediately calls SourceRing::Feed()
					// BEFORE Frame 1's Begin -> DeriveMemoWindow has ever run. Publish the derived initial window
					// once while the ring's board has no Begin window yet so Frame 1's pre-Begin Feed sizes cleanly
					// without permanently latching SourceRing::stats_.noWindow -> skeleton_tap_source.
					const uint32_t rtid = RenderTidOf(c.host);
					const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
					if (rec && (rtid == 0u || curTid == rtid))
					{
						const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(c.host);
						const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = capture
							? std::shared_ptr<VpSkeleton::ISourceRingFeed>()
							: VpSkeleton::SourceRingFeeds::Find(c.host);
						Vpv::Capture::SourceRing* const ring = capture
							? &capture->sourceRing
							: dynamic_cast<Vpv::Capture::SourceRing*>(feed.get());
						if (ring != nullptr && ring->Wanted())
						{
							VpSkeleton::QueueWindow existing;
							const bool haveExisting = ring->Board().Read(&existing);
							if (!haveExisting || existing.current == 0u)
							{
								const QueueShape qs = CurrentQueue(c.host);
								VpSkeleton::QueueWindowTerms t;
								if (qs.wired & QueueShape::kRenderAhead)
								{
									t.renderAhead = uint16_t(CappedRenderAhead(qs.renderAhead));
									t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kRenderAhead);
								}
								const unsigned liveLead = view.size > 255u ? 255u : unsigned(view.size);
								const unsigned rawLead = (qs.wired & QueueShape::kLaneLead)
									? (std::max<unsigned>)(qs.laneLead, liveLead)
									: liveLead;
								t.laneLead = uint16_t((std::min<unsigned>)(rawLead, LaneLeadCap(qs.renderAhead)));
								t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kLaneLead);
								if (qs.wired & QueueShape::kLookAhead)
								{
									t.lookAheadWalk = qs.lookAheadWalk;
									t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kLookAhead);
								}
								t.history = VpSkeleton::HistoryTermOf(nullptr, 0u);
								t.wired = uint8_t(t.wired | VpSkeleton::QueueWindowTerms::kHistory);
								uint64_t epoch = 0u;
								if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo))
									if (mh->memo)
										epoch = mh->memo->Epoch();
								const VpSkeleton::QueueWindow initial = VpSkeleton::DeriveWindow(t, 0u, epoch);
								if (!haveExisting || initial.ahead > existing.ahead)
									ring->Board().Publish(initial);
							}
						}
					}
				}
				return false;
			}
			if (c.phase == RE::FramePhase::Entrance)
			{
				RecordRenderTid(c.host);
				DrainPendingReconcile(c.host);
				if (const std::shared_ptr<HostState> e = LaneStateOf(c.host))
				{
					e->budgetFeed.NoteCaptureRate(c.captureRateHz);   // S0: measured rate for the slot budget
					// W23-4p (G6): Entrance is the GPU-legal render-thread point before CollectFrameHooks;
					// ensure product textures are allocated for the active graph/dims (no-op when unchanged) and
					// dispatch any pending live GPU fills (P10/P11/P12) in topological order.
					if (e->active.load(std::memory_order_acquire) && c.seq > 0)
					{
						if (const std::shared_ptr<Bundle> b = std::atomic_load(&e->bundle))
						{
							if (b->wiring.dispatcher != nullptr && e->dispatcher && b->wiring.dispatcher == e->dispatcher.get() && e->gpuMemoryNote.empty())
							{
								e->dispatcher->FlushReleases();
								if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
									if (ls->graph.valid)
									{
										const auto carried = b->lane.TakePendingGpuCarry();
										std::vector<std::pair<VpSkeleton::ProductId, uint64_t>> uncarried;
										e->dispatcher->Configure(ls->graph, b->registry, ls->plan, b->dims, b->configuredGen, e->oldBundleJobsJoined,
											carried.empty() ? nullptr : &carried, carried.empty() ? nullptr : &uncarried);
										if (!uncarried.empty())
											b->lane.InvalidateCarriedGpu(uncarried);
									}
								const AnalysisLane::DeferredReport rep = b->lane.RunDeferredLive(static_cast<uint64_t>(c.seq));
								const bool prevDriven = e->entranceLiveDriven.exchange(true, std::memory_order_acq_rel);
								if (!prevDriven || rep.run > 0 || rep.failed > 0 || rep.stale > 0)
									Refresh(*e);
							}
							else if (e->dispatcher && !e->gpuMemoryNote.empty())
							{
								const auto uncarried = b->lane.TakePendingGpuCarry();
								const bool hadUncarried = !uncarried.empty();
								if (hadUncarried)
									b->lane.InvalidateCarriedGpu(uncarried);
								const bool cancelledLive = b->lane.CancelDeferredLive(static_cast<uint64_t>(c.seq));
								const bool releasedMem = e->dispatcher->HoldsVideoMemory();
								if (releasedMem)
									e->dispatcher->Release();
								if (hadUncarried || cancelledLive || releasedMem)
									Refresh(*e);
							}
						}
					}
				}
				return false;
			}
			if (c.phase != RE::FramePhase::Begin && c.phase != RE::FramePhase::AfterRender)
				return false;
			RecordRenderTid(c.host);
			DrainPendingReconcile(c.host);
			if (c.phase == RE::FramePhase::AfterRender)
				if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(c.host))
					if (mh->gpuDevice)
						mh->gpuDevice->FlushReleases();   // R2: GPU-legal: the owner textures released at the seal are destroyed
			if (c.phase == RE::FramePhase::Begin)
				ReconcileIfRaiseMoved(c.host);   // 15c-c8: a consumer's raising demand made / withdrawn on another thread is applied here
			const std::shared_ptr<HostRecord> rec = records_.Find(c.host);
			const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			const std::shared_ptr<MemoHost> mhPre = (c.phase == RE::FramePhase::Begin && c.seq > 0 && rec)
				? std::atomic_load(&rec->memo) : nullptr;
			// W23-BLOCKER1 + SWEEP-04: cadenceRepeat keeps sourceSequence sealed & unretired even when analysis_lane=off;
			// if analysis_lane became active between refreshes (activeRenderSeq == 0), let Begin(*st) run to seal the lane.
			if (c.phase == RE::FramePhase::Begin && c.seq > 0 && st && st->resetActiveRenderSeqPending.exchange(false, std::memory_order_acq_rel))
			{
				if (st->activeRenderSeq != 0 && st->activeRenderSeq != static_cast<uint64_t>(c.seq))
				{
					if (const std::shared_ptr<Bundle> prevB = std::atomic_load(&st->bundle))
						prevB->lane.OnFrameRetired(st->activeRenderSeq, 0u);
				}
				st->activeRenderSeq = 0;
				st->lastAfterRenderSeq = 0;
			}
			const bool laneActiveNow = st && st->active.load(std::memory_order_acquire);
			if (c.phase == RE::FramePhase::Begin && c.seq > 0
				&& ((st && st->activeRenderSeq == static_cast<uint64_t>(c.seq))
					|| (!laneActiveNow && mhPre &&
						mhPre->activeMemoSealSeq.load(std::memory_order_acquire) == static_cast<uint64_t>(c.seq))))
				return false;
			// L-CORE s3: the renderer's memo is sealed at every Begin with or without the lane. With a bound lane Begin() seals it after
			// the lane's seal (the seal reuses a publication); otherwise (no lane, lane waiting, lane off) it is sealed here.
			struct MemoSeal
			{
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				uint64_t seq = 0;
				uint64_t seals = 0;
				SkeletonModule* self = nullptr;
				const void* host = nullptr;
				~MemoSeal()
				{
					if (memo && memo->Seals() == seals)
					{
						memo->SetRenderThread(std::this_thread::get_id());
						memo->OnSeal(seq);   // releases the previous frame's GPU spots (their reserve) before the next grant
						self->PlanNoLaneGpu(host);
					}
				}
			} memoSeal;
			memoSeal.self = this;
			memoSeal.host = c.host;
			std::shared_ptr<MemoHost> memoHost;
			if (c.phase == RE::FramePhase::Begin && c.seq > 0)
				if ((memoHost = rec ? std::atomic_load(&rec->memo) : nullptr))
				{
					memoHost->activeMemoSealSeq.store(static_cast<uint64_t>(c.seq), std::memory_order_release);
					memoSeal.memo = memoHost->memo;
					memoSeal.seq = static_cast<uint64_t>(c.seq);
					memoSeal.seals = memoSeal.memo->Seals();
				}
			if (memoHost)
				DeriveMemoWindow(c.host, memoHost, memoSeal.seq, st);
			if (!st || !st->active.load(std::memory_order_acquire) || c.seq <= 0)
				return false;
			const uint64_t epoch = VpFrameAnalysis::SourceFrameTap::Epoch();
			if (epoch != st->seenEpoch)
			{
				st->seenEpoch = epoch;
				if (st->ownerGen != VpFrameAnalysis::SourceFrameTap::Generation(c.host))
				{
					Reconcile(c.host, -1);   // stale state of a dead renderer at this address: rebuild
					return false;
				}
				if (!VpFrameAnalysis::SourceFrameTap::Wants(c.host))
					Reconcile(c.host, -1);   // the tap was lost: register it again
			}
			if (c.phase == RE::FramePhase::Begin)
			{
				// W23-BLOCKER1: retire the prior source frame ONCE now that all its motionDraws and cadenceRepeats are done.
				if (st->activeRenderSeq != 0 && st->activeRenderSeq != static_cast<uint64_t>(c.seq))
				{
					if (const std::shared_ptr<Bundle> prevB = std::atomic_load(&st->bundle))
						prevB->lane.OnFrameRetired(st->activeRenderSeq, 0u);
					st->activeRenderSeq = 0;
				}
				st->activeRenderSeq = static_cast<uint64_t>(c.seq);
				Begin(*st, c.seq, c.width, c.height);
			}
			else
			{
				const RE::DrawJob* job = RE::PayloadOf<RE::DrawJob>(c);
				// Direct unit tests pass phaseData == nullptr and expect immediate retire; live NotifyAfterRender passes
				// DrawJob* and defers retire until the next distinct Begin / Flush / GpuReleased so multi-draw & cadenceRepeat stay pinned.
				const bool retireSourceFrame = !job;
				const bool secondaryDraw = c.seq > 0 && st->lastAfterRenderSeq == static_cast<uint64_t>(c.seq);
				if (c.seq > 0)
					st->lastAfterRenderSeq = static_cast<uint64_t>(c.seq);
				const bool backlogDrain = job && job->backlogDrain;
				const bool runPostSubmitGap = !job || (job->rendered && !secondaryDraw && !backlogDrain);
				AfterRender(*st, c.seq, retireSourceFrame, false, 0u, runPostSubmitGap, secondaryDraw);
				if (backlogDrain && job->rendered && !secondaryDraw)
				{
					st->lastPostSubmitGapSeq = static_cast<uint64_t>(c.seq);
					st->lastPostSubmitGapMs = 0.0;
					++st->gapsSkipped;
				}
			}
			return false;   // observation only: never a take-over
		}

		// R12 AfterPresent: ONE call per frame at the end of the host's present block (refs/107 S5). The kind maps onto the spare slot's trigger;
		// the slot keys per SOURCE frame (a cadence repeat keeps its film frame's key), so it fires at most once per source frame. Inert (no write
		// to the outcome) without an active lane for this host or with no sequence. Render thread.

		// The input-queue term of the lane lead. CALL CONTRACT: any thread, any rate (the host calls it once per frame; calls in bursts or several
		// per frame are fine): every call is one timestamped sample of the queue size, and the published value is the LOWEST size among the samples of
		// the last kLeadWindowSeconds of real time (a fall is taken at once, a rise only when the whole window is above it). A host that stops calling
		// leaves the last value published; the lane lead then ages out through the starve peak, not by itself. PublishLaneLead is a
		// compare-and-swap that leaves the other terms alone and does nothing when the value did not change.
		void SkeletonModule::OnCollectAhead(HostState& st, const RE::QueueView& view)
		{
			const uint8_t size = view.size > 255u ? uint8_t(255) : uint8_t(view.size);
			PublishLaneLead(st.host, double(LowestLeadSample(st.leadMutex, st.leadWindow, nowUs_(), size)));
			if (view.plannedAheadKnown)
				PublishPlannedAhead(st.host, view.plannedAhead);
		}

		void SkeletonModule::Begin(HostState& st, int64_t seqIn, int hintWidth, int hintHeight)
		{
			const uint64_t seq = static_cast<uint64_t>(seqIn);
			const uint64_t now = nowUs_();
			if (st.lastBeginUs != 0 && now > st.lastBeginUs)
			{
				const double dtMs = static_cast<double>(now - st.lastBeginUs) / 1000.0;
				if (dtMs >= 0.5 && dtMs <= 1000.0)   // a pause or a burst is not a period
					st.periodMs = st.periodMs > 0.0 ? 0.9 * st.periodMs + 0.1 * dtMs : dtMs;
			}
			st.lastBeginUs = now;
			++st.frames;

			const std::shared_ptr<Resync::HostResync> resync = Resync::ResyncExtension::LookupFor(st.host);
			VpSeal::FrameSeal* seal = resync ? &resync->seal : nullptr;
			if (!resync || !resync->Sealing())
			{
				if (std::atomic_load(&st.bundle) || std::atomic_load(&st.pendingCarryBundle))
					StopBundle(st);
				st.waiting = "waiting: shared FrameSeal unavailable";
				Refresh(st);
				return;
			}
			if (!st.sealHooked)
			{
				if (std::atomic_load(&st.bundle) || std::atomic_load(&st.pendingCarryBundle))
					StopBundle(st);
				st.waiting = "waiting: the shared seal was not available when the lane was switched on (switch the lane on again)";
				Refresh(st);
				return;
			}
			if (!seal->Current())
			{
				if (std::atomic_load(&st.bundle) || std::atomic_load(&st.pendingCarryBundle))
					StopBundle(st);
				st.waiting = "waiting: no Indicator sealed yet";
				Refresh(st);
				return;
			}
			uint32_t srcW = st.srcW.load(std::memory_order_relaxed);
			uint32_t srcH = st.srcH.load(std::memory_order_relaxed);
			if ((srcW == 0 || srcH == 0) && hintWidth > 0 && hintHeight > 0)
			{
				srcW = static_cast<uint32_t>(hintWidth);
				srcH = static_cast<uint32_t>(hintHeight);
			}
			const Dims dims{ srcW, srcH };
			if (dims.width == 0 || dims.height == 0)
			{
				if (std::atomic_load(&st.bundle) || std::atomic_load(&st.pendingCarryBundle))
					StopBundle(st);
				const uint64_t skipped = VpFrameAnalysis::SourceFrameTap::Skipped(st.host);
				st.waiting = skipped != 0 ?
					"waiting: source frames arrive but their luma could not be decoded (" + std::to_string(skipped) + " frame(s))" :
					"no source frames arrived yet (frame analysis starts automatically on demand)";
				Refresh(st);
				return;
			}
			st.waiting.clear();

			GpuWiring wiring;
			const uint64_t sizeKey = (uint64_t(dims.width) << 32) | dims.height;
			if (st.gpuMemorySizeKey != sizeKey || st.gpuMemoryGen != st.settingsGen.load(std::memory_order_relaxed))
			{
				st.gpuMemoryNote.clear();   // a new size or settings generation: ask again
				st.gpuMemorySizeKey = sizeKey;
				st.gpuMemoryGen = st.settingsGen.load(std::memory_order_relaxed);
			}
			// K#11 (169 AMEND) / Audit MEDIUM-2: pre-check private working memory BEFORE wiring/rebuild only when a
			// bundle build/rewire is actually needed (never polls DXGI every frame when !needPreCheck), reusing the
			// single QueryCard result inside the configure block below.
			const std::shared_ptr<Bundle> current = std::atomic_load(&st.bundle);
			const bool wantGapAhead = st.settings.gpuGap == GpuGapMode::AfterRender;
			const bool needPreCheck = !current || !SameDims(current->dims, dims)
				|| current->wiring.dispatcher == nullptr || current->wiring.gapAhead != wantGapAhead
				|| current->wiring.compactGrain != st.dispatcherCompact;
			bool preQueried = false;
			bool preKnown = false;
			CardProfile preCard;
			std::string preWhy;
			if (needPreCheck && st.dispatcher != nullptr && st.gpuMemoryNote.empty())
			{
				preQueried = true;
				if (cardOverride_)
					preCard = card_;
				preKnown = cardOverride_ || QueryCard(D3d11DeviceOf(st.host), preCard, preWhy);
				// W23-SK-H1 / W23-REG-M1: compare ONLY the unallocated delta of private working memory at `dims`
				// (sized for the upcoming tap ring depth `3 + R + L` when gap-ahead is enabled) against FreeVram,
				// so 1080p -> 4K upshifts, tap ring expansion, and lazy allocations are never bypassed.
				const QueueShape preQueue = CurrentQueue(st.host);
				const unsigned preRenderAhead = CappedRenderAhead(preQueue.renderAhead);
				const unsigned preLaneLead = (std::min<unsigned>)(preQueue.laneLead, LaneLeadCap(preQueue.renderAhead));
				// ProductGraph.cpp:389 lower bound for a non-singleton laned GpuCompute node (history >= 1, q = 1):
				// ring = history + 1 + R + L + q (+ spanExtra + leadRead + K). Use shared ComputeRequiredTapSlots helper.
				constexpr size_t kMinGpuHistory = 1;
				constexpr size_t kMinGpuLaneQ = 1;
				const size_t preMaxGpuRing = kMinGpuHistory + Vpv::Skeleton::SkeletonGpuDispatcher::kLiveTapMargin
					+ size_t(preRenderAhead) + size_t(preLaneLead) + kMinGpuLaneQ;
				const Vpv::Skeleton::SkeletonGpuDispatcher::TapSlotRequirement preTapReq =
					Vpv::Skeleton::SkeletonGpuDispatcher::ComputeRequiredTapSlots(wantGapAhead, preMaxGpuRing);
				if (preTapReq.exceedsMax)
				{
					// VPV-FALLBACK skeleton tap ring: reported visibly via SkeletonGpuDispatcher::Fallbacks() (CT-28)
					DebugLog::Log("Skeleton: pre-check required tap ring (%zu) exceeds kMaxTapRing (%zu); clamping to %zu (%s)",
						preTapReq.raw, Vpv::Skeleton::SkeletonGpuDispatcher::kMaxTapRing, preTapReq.slots, Dimensions(dims).c_str());
				}
				const size_t targetTapSlots = preTapReq.slots;
				const uint64_t needPriv = st.dispatcher->PrivateBytes(dims, wantGapAhead, targetTapSlots);
				const uint64_t heldPriv = st.dispatcher->ActualPrivateBytes(dims);
				const uint64_t privDelta = needPriv > heldPriv ? needPriv - heldPriv : 0u;
				if (preKnown && privDelta > preCard.FreeVram())
				{
					st.gpuMemoryNote = "GPU products not made: private working memory " + std::to_string(privDelta >> 20) +
						" MiB exceeds the free video memory " + std::to_string(preCard.FreeVram() >> 20) + " MiB (" +
						Dimensions(dims) + ")";
				}
			}
			wiring.dispatcher = st.gpuMemoryNote.empty() ? st.dispatcher.get() : nullptr;
			if (st.dispatcher && wiring.dispatcher == nullptr)
			{
				st.dispatcher->SetLane(nullptr);   // the old lane is about to be replaced: no dangling pointer
				st.dispatcher->SetP13Lookup(nullptr);
			}
			wiring.gapAhead = wiring.dispatcher != nullptr && wantGapAhead;
			wiring.compactGrain = wiring.dispatcher != nullptr && st.dispatcherCompact;
			wiring.p13Tap = wiring.dispatcher != nullptr && st.settings.TapRingWanted();
			const uint64_t beginDiscDone = st.queueDiscontinuityDone.load(std::memory_order_acquire);
			const uint64_t beginDiscGen = st.queueDiscontinuityGen.load(std::memory_order_acquire);
			const bool discQuietAtBegin = (beginDiscGen == beginDiscDone);
			bool resetLaneRing = false;
			{
				std::lock_guard<std::mutex> dropLock(st.dropMutex);
				resetLaneRing = st.resetLaneRingPending.exchange(false, std::memory_order_acq_rel);
			}
			const std::shared_ptr<Bundle> pendingCarry = std::atomic_exchange(&st.pendingCarryBundle, std::shared_ptr<Bundle>());
			const uint64_t pendingCarryEpoch = st.pendingCarryEpoch.exchange(0u, std::memory_order_acq_rel);
			const uint64_t pendingCarryDiscGen = st.pendingCarryDiscGen.exchange(0u, std::memory_order_acq_rel);
			std::shared_ptr<Bundle> carrySource = (discQuietAtBegin && !resetLaneRing) ? current : std::shared_ptr<Bundle>();
			if (current && (!discQuietAtBegin || resetLaneRing))
				current->lane.ClearCarried();
			const bool rebuild = !current || !SameDims(current->dims, dims) || !current->wiring.Same(wiring);
			std::shared_ptr<Bundle> b = current;
			uint64_t memoEpochPreSeed = 0;
			uint64_t discGenPreSeed = beginDiscGen;
			if (rebuild)
			{
				std::shared_ptr<VpSkeleton::SkeletonMemo> hostMemo = MemoHostOf(st.host, true);
				if (!hostMemo)
					hostMemo = std::make_shared<VpSkeleton::SkeletonMemo>();   // memo table full: the lane keeps a memo of its own (not reachable by MemoFor)
				// L-CORE s5: declare render thread immediately, strictly BEFORE BindConsumers / threads.Start() / OnRenderStart.
				hostMemo->SetRenderThread(std::this_thread::get_id());
				if (current)
				{
					memoEpochPreSeed = hostMemo->Epoch();
					if (pendingCarry)
						pendingCarry->lane.ClearCarried();
				}
				else if (pendingCarry && pendingCarry->memo == hostMemo && discQuietAtBegin && !resetLaneRing && pendingCarryDiscGen == beginDiscGen)
				{
					carrySource = pendingCarry;
					memoEpochPreSeed = pendingCarryEpoch;
					discGenPreSeed = pendingCarryDiscGen;
				}
				else if (pendingCarry)
				{
					pendingCarry->lane.ClearCarried();
				}
				const std::weak_ptr<HostState> weakSt = LaneStateOf(st.host);
				VpSkeleton::LaneLeaseOf leaseOf = [weakSt](VpSkeleton::ProductId id) {
					// Any thread: the host's CURRENT bundle is held for the call (the lease then holds the lane state).
					if (const std::shared_ptr<HostState> s2 = weakSt.lock())
						if (const std::shared_ptr<Bundle> cur = std::atomic_load(&s2->bundle))
							return cur->lane.Lease(id);
					return VpSkeleton::LaneLease();
				};
				if (current)
				{
					st.oldBundleJobsJoined = false;
					current->threads.Stop();   // GEM SK-LIFECYCLE: the current bundle's workers are joined before the replacement is built
					st.oldBundleJobsJoined = true;
				}
				if (current || carrySource || (pendingCarry && pendingCarry->memo == hostMemo))
				{
					if (const std::shared_ptr<MemoHost> mhq = MemoEntryOf(st.host))
					{
						mhq->lastPresentedSeq.store(0, std::memory_order_release);
						mhq->resetPresentLag.store(true, std::memory_order_release);
						mhq->lastBeginSeq = 0;
					}
					hostMemo->Clear();   // G0 S4: a graph rebuild is a discontinuity: every memo spot of the old graph is released
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(st.host);   // L-03: match resync-era ClearHost (:2127)
					st.spare.Reset();
					st.spare.SetBudget(0.0, 0.0);
					st.budgetFeed.ResetSource();
					st.lastOverloadSeq = 0;
				}
				const std::weak_ptr<HostRecord> weakRec = records_.Find(st.host);
				VpSkeleton::AnalysisLane::LiveFill externalLiveFill = [weakRec](
					const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& hdr, uint32_t missing) -> bool {
					if (const std::shared_ptr<HostRecord> r = weakRec.lock())
						if (const std::shared_ptr<const IExternalDemand::ExternalLiveFill> fn = std::atomic_load(&r->externalLiveFill))
							return (*fn)(n, s, live, hdr, missing);
					return false;
				};
				b = std::make_shared<Bundle>(dims, seq, nowUs_, wiring, hostMemo, std::move(leaseOf),
					std::atomic_load(&qualityFactory_),
					&st.entranceLiveDriven, st.host, std::move(externalLiveFill), &st.tapCounters);
				{
					const std::shared_ptr<VpSkeleton::PublishedSignalBroker> broker = publishedBroker_;
					const void* const pubHost = st.host;
					const std::weak_ptr<Bundle> weakBundle = b;
					b->lane.SetPublishedSink([broker, pubHost, weakBundle](VpSkeleton::ProductId id, uint64_t pubSeq) {
						if (!broker)
							return;
						broker->Notify(pubHost, id, pubSeq,
							[weakBundle](const void*, VpSkeleton::ProductId pid, uint64_t pseq, const char* what) {
								if (const std::shared_ptr<Bundle> live = weakBundle.lock())
									live->lane.NotePublishedSinkException(pid, pseq, what);
								else
								{
									try
									{
										DebugLog::Log("Skeleton: published-signal callback threw (product=%u, seq=%llu): %s",
											static_cast<unsigned>(pid),
											static_cast<unsigned long long>(pseq),
											(what != nullptr && what[0] != '\0') ? what : "unknown exception");
									}
									catch (...)
									{
									}
								}
							});
					});
				}
				b->lane.SetRegulatorSheddingEnabled(GetRegulatorGate() == RegulatorGate::Act);
				st.leadPeak = 0;   // a new lane: the best lead is measured again
				st.leadPeakAtUs = now;
				st.lastUsedLead = 0;
				b->lane.BindIndicator(seal->Current());
				b->lane.OnSealed(seq, 0);   // the shared seal already passed this frame before this lane existed
			}
			else if (b && b->memo)
			{
				// L-CORE s5: refresh render thread on kept bundle BEFORE BindConsumers / threads.Start() / OnRenderStart.
				b->memo->SetRenderThread(std::this_thread::get_id());
			}
			const uint32_t gen = st.settingsGen.load(std::memory_order_relaxed);
			const bool periodMoved = b->configuredPeriodMs > 0.0 && st.periodMs > 0.0 &&
				std::abs(st.periodMs - b->configuredPeriodMs) > 0.3 * b->configuredPeriodMs;
			const bool periodKnown = b->configuredPeriodMs <= 0.0 && st.periodMs > 0.0;
			// A render-ahead term nobody refreshed for 8 source periods is stale (render-ahead was switched off, or its plan stopped): unwire it
			// (the depths fall back to their floors, shown by skeleton_queue) instead of keeping an old value wired.
			if ((CurrentQueue(st.host).wired & QueueShape::kRenderAhead) != 0 && st.periodMs > 0.0)
			{
				const uint64_t last = st.lastQueueDepthUs.load(std::memory_order_relaxed);
				if (last != 0 && now > last + static_cast<uint64_t>(8.0 * st.periodMs * 1000.0))
					UnpublishRenderAhead(st.host);
			}
			const QueueShape fedQueue = CurrentQueue(st.host);   // one snapshot per frame: a feed on another thread never races the graph build
			QueueShape queue = fedQueue;
			// The ring slots bound R + L together (RingSlotBudget); a feed above them is capped here, and the cap is shown (skeleton_lane_lead).
			queue.renderAhead = uint8_t(CappedRenderAhead(fedQueue.renderAhead));
			const unsigned leadCap = LaneLeadCap(fedQueue.renderAhead);
			queue.laneLead = uint8_t((std::min<unsigned>)(fedQueue.laneLead, leadCap));
			// A11: cap plannedAhead so plannedAhead + 1 stays within the same ring-slot headroom budget.
			const unsigned plannedCap = leadCap > 0u ? (leadCap - 1u) : 0u;
			queue.plannedAhead = uint8_t((std::min<unsigned>)(fedQueue.plannedAhead, plannedCap));
			st.queueFed = fedQueue;
			st.queueUsed = queue;
			if (fedQueue.wired & QueueShape::kLaneLead)
			{
				// A decaying peak: the best lead of the last kLeadPeakHoldSeconds. A lead that stays lower for that long is the new normal (the
				// starve entry releases by itself); a dip shorter than that is shown.
				if (queue.laneLead >= st.leadPeak || now > st.leadPeakAtUs + static_cast<uint64_t>(kLeadPeakHoldSeconds * 1e6))
				{
					st.leadPeak = queue.laneLead;
					st.leadPeakAtUs = now;
				}
				if (queue.laneLead < st.lastUsedLead)
					++st.starveEvents;   // the queue the lane can look into got shorter: shown as skeleton_queue_starve while below the peak
				st.lastUsedLead = queue.laneLead;
			}
			const bool queueMoved = b->configuredQueue != queue;   // the record histories follow the queue (R + L + look-ahead)
			// MV7: the declared VRAM users (optical-flow engines, interpolator, camera model, BasicChroma's output, ...) moved: re-plan, but not
			// more often than a moved period (a producer re-sizing its textures must not rebuild the graph every frame).
			const uint64_t vramVersion = VpSkeleton::VramUsers::Instance().Version();
			const bool vramMoved = b->configuredVramVersion != vramVersion
				&& b->framesSinceConfigure >= kReconfigureMinFrames;
			const uint64_t extVersion = externalVersion_.load(std::memory_order_acquire);
			// external demand changed: re-plan at once (rare); the shortfall moved: re-plan, but at most once per kVramReplanMinGapFrames (CB-B-4)
			const bool extMoved = b->configuredExtVersion != extVersion
				|| (st.vramReplan && b->framesSinceConfigure >= kVramReplanMinGapFrames);
			// GEM-W1A S1, restored by GF-P2b MUST-4 (GV AMEND 1): the memo's GPU need follows its window (re-derived every frame) and its
			// lazily registered GPU fills (P1 GPU / edge map register at Entrance, after the first Begin's Configure), neither in QueueShape.
			// A bound lane is planned only here (PlanNoLaneGpu returns early), so a moved need re-plans, rate-limited like vramMoved (as the
			// no-lane path re-plans on plannedNeed). The lane's Configure re-plans a kept graph whose plan moved (AnalysisLane.h, MUST-4 (2)).
			const std::vector<uint64_t> memoLevels = b->memo->GpuNeedLevels();
			const uint64_t memoNeed = memoLevels.empty() ? 0u : memoLevels.front();
			const bool memoNeedMoved = b->configuredMemoNeed != memoNeed
				&& ((b->configuredMemoNeed == 0 && memoNeed != 0) || b->framesSinceConfigure >= kReconfigureMinFrames);
			const bool wantNonDiscontinuityReconfig = queueMoved || vramMoved || extMoved || memoNeedMoved
				|| ((periodMoved || periodKnown) && b->framesSinceConfigure >= kReconfigureMinFrames)
				|| b->framesSinceConfigure >= kNoLaneReplanFrames;
			const bool discontinuityRebuild = b->lane.NeedsDiscontinuityRebuild(seq);
			if (rebuild || discontinuityRebuild || resetLaneRing || ((b->configuredGen != gen || wantNonDiscontinuityReconfig) && !b->lane.HasInFlightGpuJob()))
			{
				CardProfile card;
				std::string why;
				bool known = false;
				if (preQueried)
				{
					card = preCard;
					why = preWhy;
					known = preKnown;
				}
				else
				{
					if (cardOverride_)
						card = card_;
					known = cardOverride_ || QueryCard(D3d11DeviceOf(st.host), card, why);
				}
				st.cardNote = known ? std::string() : why;
				TierInput tier;
				tier.framePeriodMs = st.periodMs;
				// F153: Feed live allocated P10/P10c buffer bytes (`hold.bytes`) into PlanTiers::actual.
				if (const GrainSplit::Gpu::GrainSplitOwnerModule* gsOwner = static_cast<const GrainSplit::Gpu::GrainSplitOwnerModule*>(
					Hub::ExtensionHub::Instance().Query(GrainSplit::Gpu::GrainSplitOwnerModule::kQueryId)))
				{
					gsOwner->AppendActualBuffers(tier.actual);
				}
				// MV7: the VRAM users outside the product catalog. What they hold is already inside the adapter's CurrentUsage, so it is VP's own
				// usage (re-planned, never counted twice) and each user is in the plan: the lane products are granted what is left.
				// OVER-GRANT NOTE: a STEPPED user (BasicChroma's output) that the plan sheds still holds its texture until its own module frees it
				// (nothing frees it for the governor yet), so the plan alone would grant that memory to products while it is occupied. The bytes a
				// user holds above what the plan gave it are planned as TRANSIENT in the next Configure (vramShortfall, below), and the plan's own
				// ownUsage drops only when the module Withdraws (VramUsers::Take: heldBytes follows Declare / Withdraw, never the plan).
				const VpSkeleton::VramUsers::Snapshot declared = VpSkeleton::VramUsers::Instance().Take();
				tier.otherUsers = declared.users;
				{
					// GEM SK-VRAM: the memo's GPU spots are a user of the SAME ledger (as PlanNoLaneGpu / MemoGpuGrant.h): added here from its
					// need levels, so the plan's scratch-arena grant (read below) exists. No second ledger.
					if (memoNeed != 0)
						tier.otherUsers.push_back(VpSkeleton::MakeMemoVramUser(memoLevels, "skeleton memo"));
				}
				// K#11 (162 AS-IS): include the skeleton's own held VRAM (memo GPU spots + dispatcher product/graveyard textures)
				// so PlanVram does not double-count them as other-app usage. PrivateBytes stays outside ownUsageBytes.
				uint64_t ownHeld = declared.heldBytes + b->memo->GpuBytes();
				if (wiring.dispatcher != nullptr)
					ownHeld += wiring.dispatcher->AllocatedBytes() + wiring.dispatcher->GraveyardBytes();
				tier.ownUsageBytes = ownHeld;
				// CB-B-4: a user the last plan stepped down that still holds more than its grant is HELD at that level (VramUser::holdLevel):
				// its held bytes count once inside the plan, not again as transient pressure that sheds it (or others) a second time.
				// Recompute shortfall strictly from current declared.heldById (never stale st.vramShortfall) so a user that already
				// obeyed a shed and freed its memory (h.second <= g->bytes) never injects phantom transient bytes that cascade-shed
				// higher-priority Tier::T1 users (Temporal Detail, camera NVOF) on the replan.
				uint64_t heldUsed = 0;
				uint64_t liveUnheldShortfall = 0;
				if (const std::shared_ptr<const VpSkeleton::GovernorPlan> prevPlan = b->lane.CurrentGovernorPlan())
				{
					for (const std::pair<uint16_t, uint64_t>& h : declared.heldById)
					{
						const VpSkeleton::UserGrant* g = prevPlan->Find(h.first);
						if (!g || g->bytes >= h.second)
							continue;
						bool heldInUser = false;
						if (g->reduced)
						{
							for (VpSkeleton::VramUser& u : tier.otherUsers)
							{
								if (u.id == h.first)
								{
									u.holdLevel = g->level;
									u.heldBytes = h.second;
									heldUsed += h.second - g->bytes;
									heldInUser = true;
									break;
								}
							}
						}
						if (!heldInUser)
							liveUnheldShortfall += h.second - g->bytes;
					}
				}
				tier.transientBytes = liveUnheldShortfall;
				st.vramShortfallUsed = heldUsed + liveUnheldShortfall;
				st.vramReplan = false;
				GraphSettings gs;
				gs.dims = dims;
				gs.renderAhead = queue.renderAhead;
				gs.laneLead = queue.laneLead;
				gs.plannedAhead = (queue.wired & QueueShape::kPlannedAhead) ? queue.plannedAhead : 0u;
				const size_t capacity = resync->queueCapacity.load(std::memory_order_acquire);
				gs.queueDepth = static_cast<uint16_t>((std::max<size_t>)(4u, (std::min<size_t>)(capacity, 64u)));
				gs.lookAheadWalk = queue.lookAheadWalk;
				gs.ofaPresent = false;
				gs.cardProfileKey = card.Identity();
				ConsumerDecl report;
				report.id = 1;
				report.name = "skeleton.report";
				AddReportConsumes(report, st.laneRaise.empty());
				std::vector<ConsumerDecl> consumers{ report };
				// SK-W stage D: the consumers other components declared (the camera link): their products and ancestors join the graph.
				std::vector<VpSkeleton::ProductId> outside;
				size_t duplicates = 0;
				bool wantsFit = false;
				CollectExternal(st.host, consumers, outside, wantsFit, duplicates);
				st.externalConsumers = consumers.size() - 1;
				st.externalDuplicates = duplicates;
				st.wantsCameraFit = wantsFit;
				// 15c-c8: the engine feed runs for an external consumer that reads the engine's pair / field or a camera product (whose inputs they
				// are), not for every external consumer: the LED drive reads P4 only, and a feed without a reader is work (and an "engine feed"
				// notice) with no consumer.
				st.feedNeeded = false;
				for (size_t i = 1; i < consumers.size(); ++i)
					st.feedNeeded = st.feedNeeded || ReadsEngineProduct(consumers[i]) || ReadsCameraProduct(consumers[i]);
				if (st.feedNeeded)
					for (VpSkeleton::ProductId p : { VpSkeleton::kP2VectorPair, VpSkeleton::kP2mMatcherPair, VpSkeleton::kP3AnalysisField })
					{
						bool have = false;
						for (VpSkeleton::ProductId q : outside)
							have = have || q == p;
						if (!have)
							outside.push_back(p);   // the engine feed publishes the pair and the field; the lane never makes them
					}
				b->lane.SetRegulatorSheddingEnabled(GetRegulatorGate() == RegulatorGate::Act);
				b->lane.SetStormHold(Resync::ResyncExtension::StormHeld(st.host));
				// The dispatcher's private working memory (tap ring, grain-split working textures) is outside the product
				// declarations the governor plans: count it as used, and refuse the GPU products when it alone does not fit.
				if (wiring.dispatcher != nullptr)
				{
					// W23-SK-H1 / W23-REG-M1: charge only the unallocated delta of private working memory at `dims`
					// (budgeted for the upcoming tap ring depth `3 + R + L`), so upshifts, tap ring growth, and
					// lazily allocated splitters are budgeted without double-counting held taps.
					constexpr size_t kMinGpuHistory = 1;
					constexpr size_t kMinGpuLaneQ = 1;
					const unsigned cappedR = CappedRenderAhead(queue.renderAhead);
					const unsigned cappedL = (std::min<unsigned>)(queue.laneLead, LaneLeadCap(queue.renderAhead));
					const size_t cfgMaxGpuRing = kMinGpuHistory + Vpv::Skeleton::SkeletonGpuDispatcher::kLiveTapMargin
						+ size_t(cappedR) + size_t(cappedL) + kMinGpuLaneQ;
					const Vpv::Skeleton::SkeletonGpuDispatcher::TapSlotRequirement cfgTapReq =
						Vpv::Skeleton::SkeletonGpuDispatcher::ComputeRequiredTapSlots(wiring.gapAhead, cfgMaxGpuRing);
					if (cfgTapReq.exceedsMax)
					{
						// VPV-FALLBACK skeleton tap ring: reported visibly via SkeletonGpuDispatcher::Fallbacks() (CT-28)
						DebugLog::Log("Skeleton: configure required tap ring (%zu) exceeds kMaxTapRing (%zu); clamping to %zu (%s)",
							cfgTapReq.raw, Vpv::Skeleton::SkeletonGpuDispatcher::kMaxTapRing, cfgTapReq.slots, Dimensions(dims).c_str());
					}
					const size_t targetTapSlots = cfgTapReq.slots;
					const uint64_t needPriv = wiring.dispatcher->PrivateBytes(dims, wiring.gapAhead, targetTapSlots);
					const uint64_t heldPriv = wiring.dispatcher->ActualPrivateBytes(dims);
					const uint64_t privDelta = needPriv > heldPriv ? needPriv - heldPriv : 0u;
					if (known && privDelta > card.FreeVram())
					{
						st.gpuMemoryNote = "GPU products not made: private working memory " + std::to_string(privDelta >> 20) +
							" MiB exceeds the free video memory " + std::to_string(card.FreeVram() >> 20) + " MiB (" +
							Dimensions(dims) + ")";
					}
					card.vramUsageBytes += privDelta;
				}
				// The registry is the Bundle's: the tap form (TapFormProducts) when a GPU dispatcher is wired, else the plain one;
				// either way built with the measured source period and the queue frames: the record histories
				// (quality_pattern, td.trail_summary) are max(floor seconds, queue x period).
				b->registry = Bundle::MakeRegistry(b->wiring, st.periodMs, VpSkeleton::QueueFrames(gs), b->dims);
				// Stop lane workers before Configure so no CPU worker job is mid-write on the old state
				// while CarryCpuFrom snapshots published slots (restarted below if startWorkers_).
				if (b->threads.Running())
					b->threads.Stop();
				b->lane.SetHost(st.host);
				b->lane.SetExternalProducts(outside);
				if (resetLaneRing && !rebuild)
					b->lane.RebuildCleanWithoutCarry(st.settings.lane, b->registry, consumers, gs, card, tier, seq, false,
						startWorkers_ ? (seq + 1u) : seq);
				else
					b->lane.Configure(st.settings.lane, b->registry, consumers, gs, card, tier, seq, false,
						startWorkers_ ? (seq + 1u) : seq);
				const auto discontinuityMoved = [&]() -> bool {
					return b->memo->Epoch() != memoEpochPreSeed
						|| st.queueDiscontinuityGen.load(std::memory_order_acquire) != discGenPreSeed
						|| st.queueDiscontinuityDone.load(std::memory_order_acquire) != discGenPreSeed;
				};
				bool seededCpu = false;
				if (rebuild && carrySource && carrySource->memo == b->memo && SameDims(carrySource->dims, dims) && !discontinuityMoved())
				{
					// Carry live-stamp-valid pure causal CPU products (P1/P4) into the replacement lane's own
					// SlotTable + carried_ cache across same-dims wiring/dispatcher rebuilds (if no concurrent OnQueue
					// reset/flush or resync-era discontinuity moved the epoch/generation during the rebuild window).
					b->lane.SeedCarriedCpuFrom(carrySource->lane, seq);
					seededCpu = true;
				}
				// Pre-publish check: if OnQueue or resync-era fired during SeedCarriedCpuFrom, clean `b`
				// while it is still private so stale pre-flush seeded slots are never published.
				if (seededCpu && discontinuityMoved())
				{
					b->lane.RebuildCleanWithoutCarry(st.settings.lane, b->registry, consumers, gs, card, tier, seq, false,
						startWorkers_ ? (seq + 1u) : seq);
					seededCpu = false;
				}
				if (rebuild && carrySource && !seededCpu)
					carrySource->lane.ClearCarried();
				if (!st.gpuMemoryNote.empty())
				{
					const auto uncarried = b->lane.TakePendingGpuCarry();
					if (!uncarried.empty())
						b->lane.InvalidateCarriedGpu(uncarried);
				}
				if (rebuild)
				{
					// Published after the graph is configured and BEFORE BindConsumers binds the lane to memo,
					// so off-thread Acquire never sees LaneBound() == true with a null/unconfigured bundle.
					// Dekker-ordered with OnQueue / seal->AddProvider (gen++ + seq_cst fence -> load bundle; here store bundle + seq_cst fence -> check epoch & gen/done).
					std::atomic_store(&st.bundle, b);
					std::atomic_thread_fence(std::memory_order_seq_cst);
					if (discontinuityMoved())
					{
						if (carrySource)
							carrySource->lane.ClearCarried();
						if (seededCpu)
						{
							b->lane.RebuildCleanWithoutCarry(st.settings.lane, b->registry, consumers, gs, card, tier, seq, false,
								startWorkers_ ? (seq + 1u) : seq);
							if (!st.gpuMemoryNote.empty())
							{
								const auto uncarried = b->lane.TakePendingGpuCarry();
								if (!uncarried.empty())
									b->lane.InvalidateCarriedGpu(uncarried);
							}
						}
						else
						{
							b->lane.ClearCarried();
						}
					}
					DrainPending(st, *b);
				}
				{
					// W4-1 / AG-code (Lead 13 ruling) + W6-CARBON HIGH-3 + F24/F142:
					// Name admitted optional-fill products for FillOff (JobClass::Fill && jobbed only — never Core, Derived, or Slice/td.*).
					// Never list zero-copy views (kRebasedPlanes, kP13SourceRing) and never shed any input used by an active
					// feature reader in `consumers` (excluding the synthetic diagnostic `skeleton.report` consumer) or its
					// transitive graph inputs, or by an active memo ahead demand (e.g. P6 when EntranceOnce is active).
					std::vector<const char*> fillNames;
					std::vector<VpSkeleton::ProductId> fillIds;
					std::vector<VpSkeleton::ProductId> protectedFillIds;
					const VpSkeleton::Admission::AdmissionFacts fillFacts;
					bool activeReaderNeeded[VpSkeleton::Admission::kProductCount] = {};
					const std::shared_ptr<MemoHost> mh = MemoEntryOf(st.host);
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
					{
						if (ls->graph.valid)
						{
							for (const VpSkeleton::ConsumerDecl& c : consumers)
							{
								if (c.name != nullptr && std::string(c.name) == "skeleton.report")
									continue;
								const size_t nConsumes = (std::min)(static_cast<size_t>(c.count), VpSkeleton::kMaxConsumes);
								for (size_t k = 0; k < nConsumes; ++k)
								{
									const VpSkeleton::ProductId asked = c.consumes[k].product;
									if (static_cast<size_t>(asked) < VpSkeleton::Admission::kProductCount)
										activeReaderNeeded[asked] = true;
									for (const VpSkeleton::Node& gn : ls->graph.nodes)
										if ((gn.id == asked || gn.declared == asked)
											&& static_cast<size_t>(gn.id) < VpSkeleton::Admission::kProductCount)
											activeReaderNeeded[gn.id] = true;
								}
							}
							if (mh && mh->memo && mh->memo->HasAheadDemands())
							{
								for (const VpSkeleton::SkeletonMemo::AheadDemand& d : mh->memo->ActiveAheadDemands())
									if (d.depth > 0u && static_cast<size_t>(d.id) < VpSkeleton::Admission::kProductCount)
										activeReaderNeeded[d.id] = true;
							}
							bool changed = true;
							while (changed)
							{
								changed = false;
								for (const VpSkeleton::Node& gn : ls->graph.nodes)
								{
									if (static_cast<size_t>(gn.id) >= VpSkeleton::Admission::kProductCount
										|| !activeReaderNeeded[gn.id])
										continue;
									const size_t nIn = (std::min)(static_cast<size_t>(gn.inputCount), gn.inputs.size());
									for (size_t k = 0; k < nIn; ++k)
									{
										const VpSkeleton::ProductId inId = gn.inputs[k].product;
										if (static_cast<size_t>(inId) < VpSkeleton::Admission::kProductCount
											&& !activeReaderNeeded[inId])
										{
											activeReaderNeeded[inId] = true;
											changed = true;
										}
									}
								}
							}
							for (const VpSkeleton::Node& n : ls->graph.nodes)
							{
								const VpSkeleton::StaticClass sc = VpSkeleton::Admission::ClassOf(n.id, fillFacts);
								if (!sc.classed || !sc.jobbed || sc.cls != VpSkeleton::JobClass::Fill || !b->registry.Has(n.id))
									continue;
								const VpSkeleton::ProductDecl& decl = b->registry.Get(n.id);
								const bool isView = (n.id == VpSkeleton::kRebasedPlanes || n.id == VpSkeleton::kP13SourceRing
									|| (decl.backend == VpSkeleton::Backend::RenderOnly && decl.laneVisible));
								const bool hasActiveReader = static_cast<size_t>(n.id) < VpSkeleton::Admission::kProductCount
									&& activeReaderNeeded[n.id];
								if (isView || hasActiveReader)
								{
									protectedFillIds.push_back(n.id);
									continue;
								}
								fillIds.push_back(n.id);
								const char* nm = decl.name;
								if (nm != nullptr && nm[0] != '\0')
									fillNames.push_back(nm);
							}
						}
					}
					// Always protect zero-copy views and any active-reader Fill product on the memo even if not in ls->graph.nodes.
					protectedFillIds.push_back(VpSkeleton::kRebasedPlanes);
					protectedFillIds.push_back(VpSkeleton::kP13SourceRing);
					for (size_t pid = 0; pid < VpSkeleton::Admission::kProductCount; ++pid)
					{
						if (!activeReaderNeeded[pid])
							continue;
						const VpSkeleton::StaticClass sc = VpSkeleton::Admission::ClassOf(static_cast<VpSkeleton::ProductId>(pid), fillFacts);
						if (sc.classed && sc.cls == VpSkeleton::JobClass::Fill)
							protectedFillIds.push_back(static_cast<VpSkeleton::ProductId>(pid));
					}
					st.overload.SetOptionalFills(fillNames.empty() ? nullptr : fillNames.data(), fillNames.size());
					const bool fillsAllowed = VpSkeleton::FillAllowed(st.overload.State());
					b->lane.SetOptionalFillProducts(std::move(fillIds));
					b->lane.SetOptionalFillsAllowed(fillsAllowed);
					if (mh && mh->memo)
					{
						mh->memo->SetProtectedFillProducts(std::move(protectedFillIds));
						mh->memo->SetOptionalFillsAllowed(fillsAllowed);
					}
				}
				// GF-P2b (gate G6 C2): the lane fills take the configured consumers' declared ahead depths (rebound when they move: also after
				// an extMoved Configure whose only change is a depth, which keeps the graph).
				b->BindConsumers(consumers);
				if (rebuild && current)
					current->lane.ClearCarried();
				// Refresh the memo window immediately after BindConsumers so MakeAheadNeed sees the newly bound ahead depths (not the
				// pre-bind aheadCompute=0 snapshot from OnFrame before Begin).
				if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(st.host))
					DeriveMemoWindow(st.host, mh, seq, LaneStateOf(st.host), false);
				{
					// B1: the memo's GPU spots are budgeted against the VRAM ledger: the memo user's grant of this plan (GF-P2b S10: its own
					// id kUserSkeletonMemo, MakeMemoVramUser above; the scratch arena's kUserScratchArena / Extra grants are the arena's).
					// No grant = GPU memo fills decline visibly (NoLedgerGrant), nothing is allocated outside the ledger.
					bool memoGranted = false;
					uint64_t memoBudget = 0;
					const char* noGrantWhy = "no_governor_plan";
					// GF-P2b MUST-4 (2): the CURRENT users plan (a kept lane state's users re-plan when the memo's need moved, else the state's).
					if (const std::shared_ptr<const VpSkeleton::GovernorPlan> gp = b->lane.CurrentGovernorPlan())
					{
						if (const VpSkeleton::UserGrant* g = gp->Find(uint16_t(VpSkeleton::kUserSkeletonMemo)))
						{
							memoGranted = g->bytes > 0;
							memoBudget = g->bytes;
							if (!memoGranted)
								noGrantWhy = g->shed ? "shed_zero_bytes" : "zero_bytes_grant";
						}
						else
						{
							noGrantWhy = "user_absent_from_plan";
						}
					}
					if (!memoGranted)
					{
						// VPV-FALLBACK none: diagnostic detail for AcquireCause::NoLedgerGrant (already surfaced via FallbackCatalog)
						DebugLog::Log("Skeleton: kUserSkeletonMemo ungranted (%s; dims=%s free=%lluMiB usage=%lluMiB)",
							noGrantWhy,
							Dimensions(dims).c_str(),
							static_cast<unsigned long long>(card.FreeVram() >> 20),
							static_cast<unsigned long long>(card.vramUsageBytes >> 20));
					}
					b->memo->SetGpuBudget(memoGranted, memoBudget);
					// GF-P2b MUST-4 (3) / S10b: the ahead plan follows the grant, exactly as the no-lane path (PlanNoLaneGpu), so a memo that was
					// planned without a lane never keeps that stale plan (NotPlannedAhead limits) once a lane binds and grants it.
					VpSkeleton::AheadNeed an = b->memo->MakeAheadNeed(b->memo->Window());
					an.grantBytes = memoGranted ? memoBudget : 0u;
					b->memo->SetAheadPlan(VpSkeleton::PlanAheadLadder(an));
				}
				{
					// What the declared users still hold above their grant: planned as transient at the next Configure (once).
					uint64_t shortfall = 0;
					if (const std::shared_ptr<const VpSkeleton::GovernorPlan> gp = b->lane.CurrentGovernorPlan())
						for (const std::pair<uint16_t, uint64_t>& h : declared.heldById)
							if (const VpSkeleton::UserGrant* g = gp->Find(h.first))
								if (g->bytes < h.second)
									shortfall += h.second - g->bytes;
					if (shortfall != st.vramShortfallUsed)
						st.vramReplan = true;
					st.vramShortfall = shortfall;
					// Which look-ahead products the queue could not feed (names of the short-queue substitutions), for the starve line: built here,
					// at a graph change, not every frame.
					std::string reduced;
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
						for (const VpSkeleton::Node* n : ls->graph.ReducedNodes())
							if (n->reducedFrom != VpSkeleton::kNoProduct && b->registry.Has(n->reducedFrom))
								reduced += std::string(reduced.empty() ? "" : ", ") + b->registry.Get(n->reducedFrom).name;
					st.starveReduced = reduced;
				}
				b->configuredGen = gen;
				b->configuredPeriodMs = st.periodMs;
				b->configuredQueue = queue;
				b->configuredVramVersion = vramVersion;
				b->configuredExtVersion = extVersion;
				b->configuredMemoNeed = memoNeed;
				b->framesSinceConfigure = 0;
				++st.configures;
			}
			++b->framesSinceConfigure;
			if (startWorkers_ && st.active.load(std::memory_order_acquire) && !b->threads.Running())
				b->threads.Start();   // false (no thread) while the lane has no graph; retried each frame

			// Drops reported by the queue thread, applied here (the lane is render-thread state).
			// Sort, deduplicate, and skip already-retired sequences so explicit QueueEvent::Drop
			// notifications apply cleanly in monotonic sequence order without inventing drops.
			std::vector<uint64_t> drops;
			{
				std::lock_guard<std::mutex> lock(st.dropMutex);
				drops.swap(st.drops);
			}
			const uint64_t preDropNextRetire = b->lane.NextExpectedRetire();
			if (preDropNextRetire > 0u)
			{
				drops.erase(
					std::remove_if(drops.begin(), drops.end(),
						[preDropNextRetire](uint64_t d) { return d < preDropNextRetire; }),
					drops.end());
			}
			if (drops.size() > 1u)
			{
				std::sort(drops.begin(), drops.end());
				drops.erase(std::unique(drops.begin(), drops.end()), drops.end());
			}
			for (uint64_t d : drops)
			{
				b->lane.OnFrameDropped(d);
				++st.dropsApplied;
			}

			if ((st.feedNeeded || st.wantsCameraFit))
			{
				VpMotion::IVectorEngine* nextEngine = engineProvider_ ? engineProvider_(st.host) : (st.engine ? st.engine : DefaultEngine(st.host));
				if (nextEngine != st.engine)
				{
					const std::shared_ptr<P2LaneFeed> prevFeed = std::atomic_load(&st.p2Feed);
					if (prevFeed && st.engine != nullptr)
						st.engine->SetP2PublishSink(nullptr);
					std::atomic_store(&st.p2Feed, std::shared_ptr<P2LaneFeed>());
					if (st.engine != nullptr && st.fitWantedPushed)
					{
						st.engine->SetCameraFitWanted(false);
						st.fitWantedPushed = false;
					}
					st.engine = nextEngine;
				}
			}
			// Both directions: declaring the camera fit starts the engine (VectorDemand::Consumer::CameraFit), and WITHDRAWING the whole external
			// demand (feedNeeded and wantsCameraFit both false) must tell it so too. The push used to sit inside the "something is wanted" branch,
			// so the last demand going away left the engine running the fit for nobody.
			if (st.engine && st.wantsCameraFit != st.fitWantedPushed)
			{
				st.engine->SetCameraFitWanted(st.wantsCameraFit);
				st.fitWantedPushed = st.wantsCameraFit;
			}
			else if (!st.engine && st.fitWantedPushed)
				st.fitWantedPushed = false;
			FeedEngine(st, true);   // a field whose input slots (P1) were not published yet last time: publish before the seal of its frame
			b->lane.SetStormHold(Resync::ResyncExtension::StormHeld(st.host));
			uint32_t wait = 0;
			for (int guard = 0; guard < 64 && (wait = b->lane.DeterministicWaitUs(seq, 0)) > 0; ++guard)
				std::this_thread::sleep_for(std::chrono::microseconds(wait));   // N1: only a deterministic run or an explicit test wait
			std::vector<VpSkeleton::ProductFrameResult> sealResults;
			const std::shared_ptr<HostRecord> sealRec = records_.Find(st.host);
			const std::shared_ptr<const IExternalDemand::SealObserver> sealObs =
				sealRec ? std::atomic_load(&sealRec->sealObserver) : nullptr;
			{
				// Y1b: per-product ahead counters from the seal's frame results (by node id; P2 / P3 only; nothing is added to the lane).
				const std::vector<VpSkeleton::ProductFrameResult>& results = b->lane.OnRenderStart(seq, 0);
				for (const VpSkeleton::ProductFrameResult& r : results)
				{
					if (r.pending || r.late)
						continue;
					// HIGH-3c: clear any transient 1-frame acquire decline once the bound lane seals a valid product directly.
					if (r.final == VpSkeleton::SealOutcome::Sealed)
						b->memo->NoteServed(r.id);
					const bool ahead = r.final == VpSkeleton::SealOutcome::Sealed && !r.liveFilled;
					if (r.id == VpSkeleton::kP2VectorPair)
						++(ahead ? st.feed.p2Ahead : st.feed.p2Absent);
					else if (r.id == VpSkeleton::kP3AnalysisField)
						++(ahead ? st.feed.p3Ahead : st.feed.p3Absent);
				}
				if (sealObs)
					sealResults = results;   // X2: copied ONLY when an observer is registered (0 allocs when null / camera OFF)
			}
			b->memo->OnSeal(seq);   // B1: the previous frame's memo spots are released (lifetime = frame)
			if (sealObs)
				(*sealObs)(seq, sealResults);   // X2: lock order seal -> observer; zero SkeletonModule locks held
			{
				std::lock_guard<std::mutex> cacheLock(st.sceneMutex);
				st.sceneCacheValid = false;   // one frame's classification only
			}
			// The SCENE record of this frame, at its seal (W1-C7): once per frame, skipped when already written, and no work at all while the
			// frame-analysis store is off (no store registered for the renderer). Published here, not at the P4 slot, because only a sealed P4
			// slot is readable (ReadOf); the camera describes its pairs after the seal of their frame.
			if (FrameAnalysis::Store* sceneStore = VpFrameAnalysis::SourceFrameTap::StoreFor(st.host))
			{
				// The Host registers its store even with frame_analysis_store=false, then DISABLED: Enabled() first, so an off store costs nothing.
				if (sceneStore->Enabled())
				{
					FrameAnalysis::Scene already;
					// U7 v2: a provisional group of this module's own (written by an early reader before frame seq + 1 existed) is judged again.
					if (sceneStore->PeekScene(seq, already) && !(already.origin == FrameAnalysis::SceneOrigin::Vp && !already.confirmed))
						st.sceneAlready.fetch_add(1, std::memory_order_relaxed);
					else if (!sceneStore->HasRecord(seq) || !HasSourceFrame(st.host, seq) ||
							 (seq >= 2 && !HasP4OrSource(*b, seq - 1)) || !FillScene(st, seq, nullptr))
						st.sceneNotReady.fetch_add(1, std::memory_order_relaxed);   // no record to write into, source/previous frame dropped or not tapped yet, or no pair of P4 records: counted, not declined prematurely
				}
			}
			st.renderBeginSeq = seqIn;   // the render-only clock starts here (after the deterministic wait and the seal, which are not render work)
			st.lastRenderBeginSeq = seqIn;
			st.renderBeginUs = nowUs_();
			Refresh(st);
		}

		void SkeletonModule::AfterRender(HostState& st, int64_t seqIn, bool retireSourceFrame, bool retireOnly, uint64_t releaseFenceValue, bool runPostSubmitGap, bool secondaryDraw)
		{
			const uint64_t afterUs = nowUs_();   // first: the render-only time ends before this module's own AfterRender work
			const std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
			if (!b)
				return;
			const uint64_t seq = static_cast<uint64_t>(seqIn);
			if (!retireOnly && !secondaryDraw)
			{
				// S5: the span from the end of Begin to the entry of AfterRender is OBSERVED and shown (skeleton_regulator: observe only); the regulator is
				// fed only through NoteRenderOnlyMs. A frame without a Begin of its own, or with the period unmeasured, observes nothing (counted).
				if (st.renderBeginSeq == seqIn && st.periodMs > 0.0 && afterUs >= st.renderBeginUs)
				{
					const double renderMs = static_cast<double>(afterUs - st.renderBeginUs) / 1000.0;
					const double slackMs = st.periodMs - renderMs;
					const bool missed = renderMs > st.periodMs;
					// OBSERVED ONLY: Begin..AfterRender includes the render lock wait and the pacing sleeps, so it is not a render-only time and the
					// regulator is NOT fed with it (it would shed on waits). The regulator acts on NoteRenderOnlyMs (a span the host measured).
					++st.timing.frames;
					st.timing.missed += missed ? 1u : 0u;
					st.timing.lastSlackMs = slackMs;
					st.timing.lastRenderOnlyMs = renderMs;
					st.timing.lastPeriodMs = st.periodMs;
					st.timing.lastMissed = missed;
				}
				else
					++st.timing.skipped;
				st.renderBeginSeq = 0;
				FeedEngine(st, false);   // the pair the engine just estimated: its slots are sealed at the Begin of its frame
				if (st.dispatcher && b->wiring.dispatcher == st.dispatcher.get() && st.gpuMemoryNote.empty())
				{
					// GPU-legal (before the flush and the gap): destroy what a size / graph change queued, then (re)allocate the
					// product textures for the lane's current graph (a no-op while nothing changed). Never at Begin (no render
					// lock there). A refused product shows through the dispatcher's Fallbacks().
					st.dispatcher->FlushReleases();
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State())
						if (ls->graph.valid)
						{
							const auto carried = b->lane.TakePendingGpuCarry();
							std::vector<std::pair<VpSkeleton::ProductId, uint64_t>> uncarried;
							st.dispatcher->Configure(ls->graph, b->registry, ls->plan, b->dims, b->configuredGen, st.oldBundleJobsJoined,
								carried.empty() ? nullptr : &carried, carried.empty() ? nullptr : &uncarried);
							if (!uncarried.empty())
								b->lane.InvalidateCarriedGpu(uncarried);
						}
				}
				else if (st.dispatcher && !st.gpuMemoryNote.empty())
				{
					const auto uncarried = b->lane.TakePendingGpuCarry();
					if (!uncarried.empty())
						b->lane.InvalidateCarriedGpu(uncarried);
					if (st.dispatcher->HoldsVideoMemory())
					{
						// The memory refusal took effect after the frame that already allocated: give it all back now (GPU-legal).
						st.dispatcher->Release();
					}
				}
			}
			if (retireSourceFrame)
			{
				b->lane.OnFrameRetired(seq, releaseFenceValue);
				if (st.activeRenderSeq == seq)
					st.activeRenderSeq = 0;
			}
			if (runPostSubmitGap && st.gpuMemoryNote.empty())
			{
				if (st.periodMs > 0.0)
				{
					// Cap post-submit GPU gap against remaining frame-cycle slack after render + RenderBudget
					// 1/10 reserve (SchedulerContract.h), and record actual wall-clock ms spent so
					// OnAfterPresent's PostPresentSpare deducts it and never double-spends the same period.
					const double renderUsedMs = (std::isfinite(st.timing.lastRenderOnlyMs) && st.timing.lastRenderOnlyMs > 0.0)
						? st.timing.lastRenderOnlyMs
						: 0.0;
					const double marginMs = st.periodMs * 0.1;   // matches VpSkeleton::RenderBudget::BudgetMs (period / 10)
					const double availSlackMs = (std::max)(0.0, st.periodMs - renderUsedMs - marginMs);
					const double gapBudgetMs = (std::min)(st.periodMs * 0.5, availSlackMs);   // half-period cap matches RenderBudget unmeasured cap (SchedulerContract.h:56)
					if (gapBudgetMs > 0.0)
					{
						const uint64_t beforeGapUs = nowUs_();
						b->lane.OnPostSubmitGap(beforeGapUs + static_cast<uint64_t>(gapBudgetMs * 1000.0));
						const uint64_t afterGapUs = nowUs_();
						st.lastPostSubmitGapSeq = seq;
						st.lastPostSubmitGapMs = (afterGapUs > beforeGapUs)
							? static_cast<double>(afterGapUs - beforeGapUs) / 1000.0
							: 0.0;
						++st.gapsRun;
					}
					else
					{
						st.lastPostSubmitGapSeq = seq;
						st.lastPostSubmitGapMs = 0.0;
						++st.gapsSkipped;
					}
				}
				else
					++st.gapsSkipped;   // the frame period is not measured yet: no gap is promised
			}
		}

		// =========================================================================
	}
}
