// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// SkeletonModule Section 6: HostRecord Accessors, Queue-Shape Feeds, MemoHostOf/MemoFor & Diagnostics
#include <pch.h>
#include "SkeletonModuleInternal.h"

namespace Vpv
{
	namespace Skeleton
	{
		// 6. HostRecord Accessors, Queue-Shape Feeds, MemoHostOf/MemoFor, Owner Fills & Diagnostics
		// =========================================================================
		std::shared_ptr<HostRecord> SkeletonModule::RecordOf(const void* host, bool create) const
		{
			if (!host)
				return nullptr;
			if (std::shared_ptr<HostRecord> rec = records_.Find(host))
				return rec;
			if (!create)
				return nullptr;
			std::lock_guard<std::mutex> lock(recordCreateMutex_);
			if (std::shared_ptr<HostRecord> rec = records_.Find(host))
				return rec;
			std::shared_ptr<HostRecord> made = std::make_shared<HostRecord>(host);
			made->queueBits.store(queueBits_.load(std::memory_order_acquire), std::memory_order_release);
			if (records_.Put(host, made))
				return made;
			return records_.Find(host);
		}

		std::shared_ptr<HostState> SkeletonModule::LaneStateOf(const void* host) const
		{
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			return rec ? std::atomic_load(&rec->lane) : nullptr;
		}

		std::shared_ptr<MemoHost> SkeletonModule::MemoEntryOf(const void* host) const
		{
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			return rec ? std::atomic_load(&rec->memo) : nullptr;
		}

		void* SkeletonModule::D3d11DeviceOf(const void* host) const
		{
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			return rec ? rec->d3d11Device.load(std::memory_order_acquire) : nullptr;
		}

		bool SkeletonModule::Active(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st && st->active.load(std::memory_order_acquire);
		}
		std::string SkeletonModule::QualityPatternStatusOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
				return std::string();
			const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle);
			if (!b)
				return std::string();
			std::string out;
			for (const std::unique_ptr<VpSkeleton::ILaneProducer>* p : { &b->qualityP15, &b->qualityP15c })
				if (const QualityPattern::QualityPatternProducer* q = dynamic_cast<const QualityPattern::QualityPatternProducer*>(p->get()))
				{
					const std::string line = q->StatusLine();
					if (!line.empty())
						out += (out.empty() ? "" : "; ") + line;
				}
			return out;
		}
		// FP4: any-thread read of the host's face.mask demand via atomic release/acquire snapshot updated in Reconcile / Teardown.
		bool SkeletonModule::FaceMaskWantedOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st && st->faceWanted.load(std::memory_order_acquire);
		}
		bool SkeletonModule::TapRegistered(const void* host) const { return VpFrameAnalysis::SourceFrameTap::Wants(host); }
		std::shared_ptr<const VpSkeleton::Graph> SkeletonModule::LaneGraphOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			const std::shared_ptr<VpSkeleton::LaneState> ls = b ? b->lane.State() : nullptr;
			if (!ls || !ls->graph.valid)
				return nullptr;
			return std::shared_ptr<const VpSkeleton::Graph>(ls, &ls->graph);   // aliasing: the graph lives as long as its lane state
		}
		size_t SkeletonModule::HostStates() const
		{
			size_t n = 0;
			records_.ForEach([&n](const void*, const std::shared_ptr<HostRecord>& rec) {
				if (std::atomic_load(&rec->lane) != nullptr)
					++n;
			});
			return n;
		}
		AnalysisLane* SkeletonModule::LaneOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			return b ? &b->lane : nullptr;
		}
		VpSkeleton::SkeletonMemo* SkeletonModule::MemoOf(const void* host) const
		{
			return MemoHostOf(host, false).get();
		}

		void SkeletonModule::RecordRenderTid(const void* host)
		{
			if (!host)
				return;
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				rec->renderTid.store(static_cast<uint32_t>(GetCurrentThreadId()), std::memory_order_release);
		}

		uint32_t SkeletonModule::RenderTidOf(const void* host) const
		{
			if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
				return rec->renderTid.load(std::memory_order_acquire);
			return 0u;
		}

		void SkeletonModule::DrainPendingReconcile(const void* host)
		{
			if (!host)
				return;
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			if (!rec || !rec->pendingReconcileFlag.load(std::memory_order_acquire))
				return;
			HostRecord::PendingSettingsReconcile pending;
			{
				std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
				if (!rec->pendingReconcile.pending)
				{
					rec->pendingReconcileFlag.store(false, std::memory_order_release);
					return;
				}
				pending = std::move(rec->pendingReconcile);
				rec->pendingReconcile = HostRecord::PendingSettingsReconcile();
				rec->pendingReconcileFlag.store(false, std::memory_order_release);
			}
			Reconcile(host, pending.originalFlag, true,
				pending.hasApplied ? &pending.applied : nullptr, pending.refreshFile);
			PublishLookAheadWalk(host, pending.lookAheadWalk);
		}

		void SkeletonModule::OnOriginalPathwayRenderDrain(const void* host)
		{
			if (!host)
				return;
			RecordRenderTid(host);
			DrainPendingReconcile(host);
		}

		void SkeletonModule::MergeAtomicBits(std::atomic<uint64_t>& bits, const std::function<void(QueueShape&)>& set)
		{
			uint64_t cur = bits.load(std::memory_order_relaxed);
			for (;;)
			{
				QueueShape q = Unpack(cur);
				set(q);
				const uint64_t next = Pack(q);
				if (next == cur || bits.compare_exchange_weak(cur, next, std::memory_order_release, std::memory_order_relaxed))
					break;
			}
		}

		uint64_t SkeletonModule::QueueBitsOf(const void* host) const
		{
			if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
				return rec->queueBits.load(std::memory_order_acquire);
			return queueBits_.load(std::memory_order_acquire);
		}

		void SkeletonModule::MergeHostQueue(const void* host, const std::function<void(QueueShape&)>& set)
		{
			if (!host)
				return;
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				MergeAtomicBits(rec->queueBits, set);
		}

		void SkeletonModule::MergeAllQueues(const std::function<void(QueueShape&)>& set)
		{
			std::lock_guard<std::mutex> lock(recordCreateMutex_);
			MergeAtomicBits(queueBits_, set);
			records_.ForEach([&set](const void*, const std::shared_ptr<HostRecord>& rec) { MergeAtomicBits(rec->queueBits, set); });
		}

		void SkeletonModule::PublishQueue(const QueueShape& q)
		{
			const uint64_t bits = Pack(q);
			std::lock_guard<std::mutex> lock(recordCreateMutex_);
			queueBits_.store(bits, std::memory_order_release);
			records_.ForEach([bits](const void*, const std::shared_ptr<HostRecord>& rec) { rec->queueBits.store(bits, std::memory_order_release); });
		}

		void SkeletonModule::PublishQueue(const void* host, const QueueShape& q)
		{
			if (!host)
				return;
			const uint64_t bits = Pack(q);
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				rec->queueBits.store(bits, std::memory_order_release);
		}

		SkeletonModule::QueueShape SkeletonModule::CurrentQueue() const
		{
			uint64_t soleLaneBits = 0, soleMemoBits = 0, soleAnyBits = 0;
			size_t laneCount = 0, memoCount = 0, anyCount = 0;
			records_.ForEach([&](const void*, const std::shared_ptr<HostRecord>& rec) {
				const uint64_t bits = rec->queueBits.load(std::memory_order_acquire);
				soleAnyBits = bits;
				++anyCount;
				if (std::atomic_load(&rec->lane) != nullptr)
				{
					soleLaneBits = bits;
					++laneCount;
				}
				if (std::atomic_load(&rec->memo) != nullptr)
				{
					soleMemoBits = bits;
					++memoCount;
				}
			});
			if (laneCount == 1)
				return Unpack(soleLaneBits);
			if (laneCount == 0)
			{
				if (memoCount == 1)
					return Unpack(soleMemoBits);
				if (memoCount == 0 && anyCount == 1)
					return Unpack(soleAnyBits);
			}
			return Unpack(queueBits_.load(std::memory_order_acquire));
		}

		SkeletonModule::QueueShape SkeletonModule::CurrentQueue(const void* host) const
		{
			return Unpack(QueueBitsOf(host));
		}

		void SkeletonModule::PublishLookAheadWalk(double frames)
		{
			const unsigned w = frames > 0.0 ? (frames < 65535.0 ? unsigned(frames) : 65535u) : 0u;   // NaN and negatives: 0
			MergeAllQueues([w](QueueShape& q) { q.lookAheadWalk = uint16_t(w); q.wired = uint8_t(q.wired | QueueShape::kLookAhead); });
		}

		void SkeletonModule::PublishLookAheadWalk(const void* host, double frames)
		{
			const unsigned w = frames > 0.0 ? (frames < 65535.0 ? unsigned(frames) : 65535u) : 0u;   // NaN and negatives: 0
			MergeHostQueue(host, [w](QueueShape& q) { q.lookAheadWalk = uint16_t(w); q.wired = uint8_t(q.wired | QueueShape::kLookAhead); });
		}

		void SkeletonModule::PublishRenderAhead(double frames)
		{
			const unsigned r = frames > 0.0 ? (frames < 255.0 ? unsigned(std::ceil(frames - 1e-9)) : 255u) : 0u;   // NaN and negatives: 0
			MergeAllQueues([r](QueueShape& q) { q.renderAhead = uint8_t(r); q.wired = uint8_t(q.wired | QueueShape::kRenderAhead); });
		}

		void SkeletonModule::PublishRenderAhead(const void* host, double frames)
		{
			const unsigned r = frames > 0.0 ? (frames < 255.0 ? unsigned(std::ceil(frames - 1e-9)) : 255u) : 0u;   // NaN and negatives: 0
			MergeHostQueue(host, [r](QueueShape& q) { q.renderAhead = uint8_t(r); q.wired = uint8_t(q.wired | QueueShape::kRenderAhead); });
		}

		void SkeletonModule::PublishLaneLead(double frames)
		{
			const unsigned l = frames > 0.0 ? (frames < 255.0 ? unsigned(frames) : 255u) : 0u;
			MergeAllQueues([l](QueueShape& q) { q.laneLead = uint8_t(l); q.wired = uint8_t(q.wired | QueueShape::kLaneLead); });
		}

		void SkeletonModule::PublishLaneLead(const void* host, double frames)
		{
			const unsigned l = frames > 0.0 ? (frames < 255.0 ? unsigned(frames) : 255u) : 0u;
			MergeHostQueue(host, [l](QueueShape& q) { q.laneLead = uint8_t(l); q.wired = uint8_t(q.wired | QueueShape::kLaneLead); });
		}

		void SkeletonModule::PublishPlannedAhead(const void* host, uint8_t frames)
		{
			MergeHostQueue(host, [frames](QueueShape& q) { q.plannedAhead = frames; q.wired = uint8_t(q.wired | QueueShape::kPlannedAhead); });
		}

		void SkeletonModule::UnpublishRenderAhead()
		{
			MergeAllQueues([](QueueShape& q) { q.renderAhead = 0; q.wired = uint8_t(q.wired & ~QueueShape::kRenderAhead); });
		}

		void SkeletonModule::UnpublishRenderAhead(const void* host)
		{
			MergeHostQueue(host, [](QueueShape& q) { q.renderAhead = 0; q.wired = uint8_t(q.wired & ~QueueShape::kRenderAhead); });
		}

		void SkeletonModule::SetQueueForTesting(QueueShape q)
		{
			q.wired = QueueShape::kAll;
			PublishQueue(q);
		}

		void SkeletonModule::SetQueueForTesting(const void* host, QueueShape q)
		{
			q.wired = QueueShape::kAll;
			PublishQueue(host, q);
		}

		void SkeletonModule::PlanNoLaneGpu(const void* host)
		{
			// FIX3-D7: strictly per-host render-thread-only (never calls QueryCard or mutates MemoHost planning fields off-thread).
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			if (!rec)
				return;
			const uint32_t rtid = rec->renderTid.load(std::memory_order_acquire);
			if (rtid == 0u || static_cast<uint32_t>(GetCurrentThreadId()) != rtid)
				return;
			const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo);
			if (!mh || mh->memo->LaneBound())
				return;   // a bound lane plans the memo (its scratch-arena grant, Configure)
			VpSkeleton::SkeletonMemo& memo = *mh->memo;
			const void* const gpu = rec->plGpu.load(std::memory_order_acquire);
			const bool gpuPresent = gpu != nullptr;
			// QKP B (amendment M6): one level per ahead-ladder step; CB-C-5: into the host's reused buffer, with the memo's need version.
			const uint64_t needVersion = memo.GpuNeedLevelsInto(mh->needLevels);
			const std::vector<uint64_t>& levels = mh->needLevels;
			const uint64_t need = levels.empty() ? 0u : levels.front();
			const uint64_t vramVersion = VpSkeleton::VramUsers::Instance().Version();
			const uint64_t binds = memo.LaneBinds();
			++mh->framesSincePlan;
			if (mh->planned && mh->plannedGpuPresent == gpuPresent && mh->plannedNeedVersion == needVersion && mh->plannedNeed == need
				&& mh->plannedVramVersion == vramVersion && mh->plannedBinds == binds
				&& mh->framesSincePlan < kNoLaneReplanFrames)
				return;
			noLanePlanRecomputes_.fetch_add(1, std::memory_order_relaxed);
			mh->planned = true;
			mh->plannedGpuPresent = gpuPresent;
			mh->plannedNeed = need;
			mh->plannedNeedVersion = needVersion;
			mh->plannedVramVersion = vramVersion;
			mh->plannedBinds = binds;
			mh->framesSincePlan = 0;
			// FIX3-D7: AttachMemoGpu strictly BEFORE SetGpuDispatcherPresent(true), and release ownerFillsMutex_
			// BEFORE QueryCard (zero mutex held across DXGI calls).
			if (gpuPresent && !memo.HasGpuDevice())
			{
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				AttachMemoGpu(*mh, gpu);
			}
			// The render GPU is the "dispatcher" of a no-lane GPU fill (FrameMemo::gpu): present while the renderer's pl_gpu is known.
			memo.SetGpuDispatcherPresent(gpuPresent);
			CardProfile card;
			std::string why;
			if (cardOverride_)
				card = card_;
			const bool known = need != 0 && (cardOverride_ || QueryCard(rec->d3d11Device.load(std::memory_order_acquire), card, why));
			mh->cardWhy = known || need == 0 ? std::string() : why;
			mh->grant = VpSkeleton::PlanMemoGpuGrantLevels(card, known, VpSkeleton::VramUsers::Instance().Take().heldBytes, levels, memo.GpuBytes());
			memo.SetGpuBudget(mh->grant.granted, mh->grant.bytes);
			// The interim ahead plan (S-A / S-B only; S-C needs the delay budget feed): the first ladder step that fits the grant. Planning
			// only: it constrains the NEXT acquires (NotPlannedAhead), never evicts what is attached.
			VpSkeleton::AheadNeed an = memo.MakeAheadNeed(memo.Window());
			an.grantBytes = mh->grant.granted ? mh->grant.bytes : 0u;
			memo.SetAheadPlan(VpSkeleton::PlanAheadLadder(an));
		}


		std::shared_ptr<VpSkeleton::SkeletonMemo> SkeletonModule::MemoHostOf(const void* host, bool create) const
		{
			if (!host)
				return nullptr;
			if (const std::shared_ptr<MemoHost> m = MemoEntryOf(host))
				return m->memo;
			if (!create)
				return nullptr;
			// Never in the Original pathway (no VP-V state: Original == Bill, zero cost). GF-P2b S1 / C5-SKREDS: the renderer's own word as
			// this module recorded it at SettingsApplied (NotePathway) counts too. The hub records the pathway only AFTER its SettingsApplied
			// fan-out, so between this module's Reconcile (which removed the memo host) and that record, a MemoFor (a later module's
			// SettingsApplied handler, another thread) would otherwise make a new memo for an Original renderer.
			if (Hub::ExtensionHub::Instance().OriginalPathway(host) || RecordedPathway(host) == 1)
				return nullptr;
			// L-CORE M3: made and published UNDER the registration lock, so a RegisterOwnerFill running at the same time either sees this
			// memo in the table (and installs into it) or ran before the copy below (and is in it): never neither. A second thread making the
			// same host's memo finds the first one here.
			std::lock_guard<std::mutex> lock(ownerFillsMutex_);
			// S1 P-L1: re-check Original pathway under ownerFillsMutex_ to close TOCTOU vs Reconcile live Original switch.
			if (Hub::ExtensionHub::Instance().OriginalPathway(host) || RecordedPathway(host) == 1)
				return nullptr;
			const std::shared_ptr<HostRecord> rec = RecordOf(host, true);
			if (!rec)
				return nullptr;          // the table is full (sixteen renderers): no memo, the caller's "unavailable" shows it
			if (const std::shared_ptr<MemoHost> m = std::atomic_load(&rec->memo))
				return m->memo;
			std::shared_ptr<MemoHost> made = std::make_shared<MemoHost>(host);
			VpSkeleton::SkeletonMemo& memo = *made->memo;
			memo.SetHost(host);
			memo.SetNames(&NameRegistry());
			// GPU retire: memo spots are owner-made pl_tex objects on the D3D11 backend, whose destruction with reads still queued is
			// safe (the runtime keeps a resource alive until the GPU is done with it), so a noted read never holds a spot (G0 S4).
			memo.SetFenceCompleted([]() { return ~uint64_t(0); });
			for (const auto& kv : ownerFills_)
				memo.RegisterOwnerFill(kv.first.first, kv.first.second, kv.second.first, kv.second.second);
			AttachMemoGpu(*made, rec->plGpu.load(std::memory_order_acquire));   // R2: the sanctioned GPU context's device, when the pl_gpu is known
			std::atomic_store(&rec->memo, made);
			return made->memo;
		}

		FrameMemo SkeletonModule::MemoFor(const void* host, uint64_t seq)
		{
			const std::shared_ptr<HostRecord> rec = records_.Find(host);
			if (const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr)
				if (mhq->memo && mhq->memo->IsDropped(seq))
					return FrameMemo();
			FrameMemo fm;
			fm.memo = MemoHostOf(host, true);
			if (!fm.memo)
				return FrameMemo();
			fm.host = host;
			fm.seq = seq;
			const Hub::CurrentFrame cur = Hub::CurrentFrameOf(host);
			if (cur.Valid() && cur.seq == static_cast<int64_t>(seq) && cur.nextSeq >= 0)
			{
				fm.nextSeq = static_cast<uint64_t>(cur.nextSeq);
				fm.haveNext = true;
			}
			const std::shared_ptr<HostRecord> recAfter = rec ? rec : records_.Find(host);
			fm.gpu = recAfter ? recAfter->plGpu.load(std::memory_order_acquire) : nullptr;
			// FIX3-D7: lazily created no-lane memo on frame 1 plans GPU presence/grant strictly on this host's render thread
			// (never off-thread on producer/worker threads, and zero mutex held across QueryCard inside PlanNoLaneGpu).
			const uint32_t rtid = recAfter ? recAfter->renderTid.load(std::memory_order_acquire) : 0u;
			const bool onRenderThread = rtid != 0u && static_cast<uint32_t>(GetCurrentThreadId()) == rtid;
			// CORE-7: an undeclared memo treats no thread as the render thread (GPU / renderThreadOnly forms are WrongThread). The frame-1 GPU
			// grant here runs before the first Begin declares it, so declare it now, but only from the thread GpuCreated recorded as the
			// render thread (FIX3-D7): every other thread stays undeclared-or-foreign and keeps getting WrongThread.
			if (onRenderThread)
				fm.memo->SetRenderThread(std::this_thread::get_id());
			if (!fm.memo->LaneBound() && onRenderThread)
				PlanNoLaneGpu(host);
			return fm;
		}

		VpSkeleton::SkeletonMemo::Registration SkeletonModule::RegisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
			const std::string& unit, VpSkeleton::OwnerFill fill)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			const std::string owner = VpSkeleton::SkeletonMemo::OwnerUnitOf(id);
			if (owner.empty())
				return Reg::NotInCatalog;
			if (unit != owner)
				return Reg::NotOwner;
			if (fill.defaults.stage != 0)
				return Reg::BadDefaults;
			std::vector<std::pair<const void*, std::shared_ptr<MemoHost>>> memos;
			{
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				const auto key = std::make_pair(id, form);
				if (ownerFills_.count(key) != 0)
					return Reg::AlreadyRegistered;
				ownerFills_[key] = std::make_pair(unit, fill);
				records_.ForEach([&memos](const void* h, const std::shared_ptr<HostRecord>& rec) {
					if (const std::shared_ptr<MemoHost> m = std::atomic_load(&rec->memo))
						memos.emplace_back(h, m);
				});
			}
			const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
			for (const auto& hm : memos)
			{
				hm.second->memo->RegisterOwnerFill(id, form, unit, fill);
				// D3 / FIX3-D6 / FIX3-D7: refresh window_.aheadCompute immediately on frame 1 when a new ahead-demanding owner fill
				// registers on this host's render thread after Begin sealed frame 1, before ahead Acquire calls arrive.
				const uint32_t rtid = RenderTidOf(hm.first);
				if (fill.aheadDepth > 0 && rtid != 0u && curTid == rtid && hm.second->memo->Seals() > 0)
					DeriveMemoWindow(hm.first, hm.second, hm.second->memo->Window().current, LaneStateOf(hm.first), false);
			}
			return Reg::Registered;
		}

		VpSkeleton::SkeletonMemo::Registration SkeletonModule::ReplaceOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
			const std::string& unit, VpSkeleton::OwnerFill fill)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			const std::string owner = VpSkeleton::SkeletonMemo::OwnerUnitOf(id);
			if (owner.empty())
				return Reg::NotInCatalog;
			if (unit != owner)
				return Reg::NotOwner;
			if (fill.defaults.stage != 0)
				return Reg::BadDefaults;
			bool had = false;
			std::vector<std::pair<const void*, std::shared_ptr<MemoHost>>> memos;
			{
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				const auto key = std::make_pair(id, form);
				had = ownerFills_.count(key) != 0;
				ownerFills_[key] = std::make_pair(unit, fill);
				records_.ForEach([&memos](const void* h, const std::shared_ptr<HostRecord>& rec) {
					if (const std::shared_ptr<MemoHost> m = std::atomic_load(&rec->memo))
						memos.emplace_back(h, m);
				});
			}
			const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
			for (const auto& hm : memos)
			{
				hm.second->memo->ReplaceOwnerFill(id, form, unit, fill);
				const uint32_t rtid = RenderTidOf(hm.first);
				if (fill.aheadDepth > 0 && rtid != 0u && curTid == rtid && hm.second->memo->Seals() > 0)
					DeriveMemoWindow(hm.first, hm.second, hm.second->memo->Window().current, LaneStateOf(hm.first), false);
			}
			return had ? Reg::Replaced : Reg::Registered;
		}

		bool SkeletonModule::UnregisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form, const std::string& unit)
		{
			std::vector<std::shared_ptr<VpSkeleton::SkeletonMemo>> memos;
			{
				std::lock_guard<std::mutex> lock(ownerFillsMutex_);
				const auto it = ownerFills_.find(std::make_pair(id, form));
				if (it == ownerFills_.end() || it->second.first != unit)
					return false;
				ownerFills_.erase(it);
				records_.ForEach([&memos](const void*, const std::shared_ptr<HostRecord>& rec) {
					if (const std::shared_ptr<MemoHost> m = std::atomic_load(&rec->memo))
						memos.push_back(m->memo);
				});
			}
			for (const std::shared_ptr<VpSkeleton::SkeletonMemo>& m : memos)
				m->UnregisterOwnerFill(id, form, unit);
			return true;
		}

		size_t SkeletonModule::OwnerFillsRegistered() const
		{
			std::lock_guard<std::mutex> lock(ownerFillsMutex_);
			return ownerFills_.size();
		}
		VpSkeleton::SpareHost* SkeletonModule::SpareOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? &st->spare : nullptr;
		}
		void SkeletonModule::SetTdDeclaredSliceMs(const void* host, double sliceMs, uint8_t tdFullTier)
		{
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
			{
				const double cleanSlice = (std::isfinite(sliceMs) && sliceMs > 0.0) ? sliceMs : 0.0;
				st->budgetFeed.SetDeclaredSliceMs(cleanSlice);
				st->tdFullTier = tdFullTier;
				const VpSkeleton::SlotBudget b = st->budgetFeed.Budget();
				if (b.measured)
					st->spare.SetBudget(b.budgetMs, cleanSlice);
			}
		}
		bool SkeletonModule::SlotBudgetSnapshotOf(const void* host, double& periodMs, double& renderMs,
			double& budgetMs, bool& measured) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
				return false;
			const VpSkeleton::SlotBudget b = st->budgetFeed.Budget();
			periodMs = b.periodMs;
			renderMs = b.renderMs;
			budgetMs = b.budgetMs;
			measured = b.measured;
			return true;
		}
		bool SkeletonModule::LastFrameRenderMsOf(const void* host, double& lastRenderMs) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st)
				return false;
			const double ms = st->budgetFeed.LastFrameRenderMs();
			if (!(ms > 0.0))
				return false;
			lastRenderMs = ms;
			return true;
		}
		const VpSkeleton::OverloadState* SkeletonModule::OverloadStateOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? &st->overload.State() : nullptr;
		}
		VpSkeleton::OverloadArbiter* SkeletonModule::OverloadArbiterOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? &st->overload : nullptr;
		}
		void SkeletonModule::SetTdFullTier(const void* host, uint8_t fullTier)
		{
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
				st->tdFullTier = fullTier;
		}
		std::string SkeletonModule::OverloadFillNoticeOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->lastOverloadFillNotice : std::string();
		}
		VpSkeleton::LaneLease SkeletonModule::LeaseFor(const void* host, VpSkeleton::ProductId product)
		{
			// The bundle is held for the call only; the lease holds the lane state itself (SK-W lease rules).
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			if (!b)
				return VpSkeleton::LaneLease();
			VpSkeleton::LaneLease l = b->lane.Lease(product);
			if (!l.table || !l.table->Find(product))
				return VpSkeleton::LaneLease();   // the graph does not hold the product (no external demand for it)
			return l;
		}
		Dims SkeletonModule::DimsOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			return b ? b->dims : Dims{ 0, 0 };
		}
		bool SkeletonModule::WorkersRunning(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			return b && b->threads.Running();
		}
		void SkeletonModule::SetRegulatorGate(RegulatorGate gate)
		{
			const bool act = gate == RegulatorGate::Act;
			regulatorGate_.store(act, std::memory_order_release);
			records_.ForEach([act](const void*, const std::shared_ptr<HostRecord>& rec) {
				if (const std::shared_ptr<HostState> st = std::atomic_load(&rec->lane))
					if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
						b->lane.SetRegulatorSheddingEnabled(act);
			});
		}
		SkeletonModule::TimingFeed SkeletonModule::TimingFeedOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->timing : TimingFeed();
		}
		bool SkeletonModule::NoteRenderOnlyMs(const void* host, uint64_t seq, double renderOnlyMs)
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<Bundle> b = st ? std::atomic_load(&st->bundle) : nullptr;
			if (!b || !std::isfinite(st->periodMs) || !(st->periodMs > 0.0) || !std::isfinite(renderOnlyMs) || !(renderOnlyMs >= 0.0))
				return false;
			++st->timing.noted;   // B4 S2: recorded in both gates
			st->timing.notedMsSum += renderOnlyMs;
			st->timing.lastNotedMs = renderOnlyMs;
			if (GetRegulatorGate() != RegulatorGate::Act)
				return true;   // observe only: the regulator is not fed, nothing is shed
			b->lane.OnFrameTiming(seq, st->periodMs - renderOnlyMs, renderOnlyMs, renderOnlyMs > st->periodMs);
			++st->timing.fed;
			st->timing.measured = true;
			return true;
		}
		uint64_t SkeletonModule::VramPendingFreeOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->vramShortfall : 0u;
		}
		SkeletonModule::QueueInUse SkeletonModule::QueueInUseOf(const void* host) const
		{
			QueueInUse out;
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
			{
				out.fed = st->queueFed;
				out.used = st->queueUsed;
				out.leadPeak = st->leadPeak;
				out.starveEvents = st->starveEvents;
			}
			return out;
		}
		unsigned long long SkeletonModule::ContainedFaults() { return Faults().load(std::memory_order_relaxed); }
		const SkeletonGpuDispatcher* SkeletonModule::GpuDispatcherFor(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->dispatcher.get() : nullptr;
		}
		const void* SkeletonModule::MemoDeviceGpuForTesting(const void* host) const
		{
			const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
			if (!mh)
				return nullptr;
			std::lock_guard<std::mutex> lock(ownerFillsMutex_);   // as the attach / detach sites
			return mh->gpuDevice ? mh->gpuDevice->OwnerGpu() : nullptr;
		}
		unsigned long long SkeletonModule::GpuDispatchersCreated() { return DispatchersCreated().load(std::memory_order_relaxed); }

		// =========================================================================
	}
}
