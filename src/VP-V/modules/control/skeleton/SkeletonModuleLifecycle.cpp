// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// SkeletonModule Sections 7-8: Lifecycle, Reconcile, Teardown & External Demand
#include <pch.h>
#include "SkeletonModuleInternal.h"

namespace Vpv
{
	namespace Skeleton
	{
		// 7. Render-Thread Lifecycle, Reconcile & Teardown
		// =========================================================================
		void SkeletonModule::OnLifecycle(RE::LifecycleFacts& f)
		{
			if (!f.host && f.kind != RE::Lifecycle::Shutdown)
				return;
			switch (f.kind)
			{
			case RE::Lifecycle::GpuCreated:
				RecordRenderTid(f.host);
				// Audit S3: a memo device still attached at GpuCreated belongs to a renderer that never sent GpuReleased (a dead device,
				// whatever the new pl_gpu's address): abandoned before the new one is known, so a same-address pl_gpu is never mistaken
				// for it (its pl_dispatch is forgotten, not reused). Covers a memo-only host too (no lane state).
				{
					bool laneGpuDispatcher = false;   // GF-P2b MUST-3: the presence a bound lane keeps once the device is gone
					if (const std::shared_ptr<HostState> hs = LaneStateOf(f.host))
						if (const std::shared_ptr<Bundle> hb = std::atomic_load(&hs->bundle))
							laneGpuDispatcher = hb->lane.HasGpuDispatcher();
					std::lock_guard<std::mutex> lock(ownerFillsMutex_);   // SHOULD 1: the lock BEFORE the Find, so a MemoHostOf registration cannot slip between them
					if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(f.host))
					{
						mh->activeMemoSealSeq.store(0, std::memory_order_release);
						DetachMemoGpu(*mh, false, laneGpuDispatcher);
					}
				}
				if (const std::shared_ptr<HostRecord> rec = RecordOf(f.host, true))
				{
					rec->d3d11Device.store(f.device, std::memory_order_release);   // the raw device, for the video memory query only
					rec->plGpu.store(static_cast<const void*>(f.gpu), std::memory_order_release);   // 70b G5: the renderer's pl_gpu (null in a unit test: no GPU products)
				}
				Reconcile(f.host, -1);
				{
					std::lock_guard<std::mutex> lock(ownerFillsMutex_);   // SHOULD 1: the lock BEFORE the Find, so a MemoHostOf registration cannot slip between them
					if (const std::shared_ptr<MemoHost> mh = MemoEntryOf(f.host))
						AttachMemoGpu(*mh, f.gpu);   // R2: a memo made before the device was known gets its GPU context device now
				}
				break;
			case RE::Lifecycle::SettingsApplied:
			{
				PublishLookAheadWalk(f.host, f.value);   // the host passes the motion look-ahead depth (frames) here: the one queue term it delivers
				NotePathway(f.host, f.code != 0 ? 1 : 0);   // 15c-c8: kept for the demand-driven reconciles (never a raise in Original)
				const uint32_t rtid = RenderTidOf(f.host);
				const uint32_t curTid = static_cast<uint32_t>(GetCurrentThreadId());
				if (rtid != 0u && curTid != rtid)
				{
					// Off-render-thread SettingsApplied: stage and defer Reconcile (and any pl_gpu teardown/rebuild)
					// to the render thread's next Begin/Entrance/AfterRender (or drop cleanly on GpuReleased/Shutdown).
					if (const std::shared_ptr<HostRecord> rec = RecordOf(f.host, true))
					{
						{
							std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
							rec->pendingReconcile.pending = true;
							rec->pendingReconcile.originalFlag = f.code != 0 ? 1 : 0;
							rec->pendingReconcile.lookAheadWalk = f.value;
							if (const RE::AppliedVpvSections* sections = static_cast<const RE::AppliedVpvSections*>(f.appliedSections))
							{
								rec->pendingReconcile.hasApplied = true;
								rec->pendingReconcile.applied = Skeleton::ParseSection(sections->skeleton);
								rec->pendingReconcile.refreshFile = false;
							}
							else
							{
								rec->pendingReconcile.hasApplied = false;
								rec->pendingReconcile.applied = Settings();
								rec->pendingReconcile.refreshFile = true;
							}
							rec->pendingReconcileFlag.store(true, std::memory_order_release);
						}
						if (f.code != 0)
						{
							// HIGH-1: Live VP-V -> Original off the render thread: immediately step down CPU workers,
							// taps, face producer, and store/seal demand (zero pl_gpu calls), while deferring pl_gpu
							// teardown (SkeletonGpuDispatcher + OwnerGpuDevice) to OnOriginalPathwayRenderDrain.
							VpFrameAnalysis::SourceFrameTap::SetStoreDemand(f.host, false, std::string());
							Resync::ResyncExtension::SetSealDemand(f.host, false, false);
							if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(f.host))
							{
								capture->sourceRing.SetChromaAheadWanted(false);
								capture->sourceRing.SetWanted(false);
							}
							if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(f.host))
							{
								feed->SetChromaAheadWanted(false);
								if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
									ring->SetWanted(false);
							}
							VpFrameAnalysis::SourceFrameTap::Unregister(f.host);
							VpFrameAnalysis::SourceFrameTap::Unregister(f.host, FaceMask::kTapSinkName);
							if (const std::shared_ptr<HostState> st = std::atomic_load(&rec->lane))
							{
								st->active.store(false, std::memory_order_release);
								st->reporting.store(false, std::memory_order_release);
								st->faceWanted.store(false, std::memory_order_release);
								st->tapRingWanted.store(false, std::memory_order_release);
								st->chromaAheadActive.store(false, std::memory_order_release);
								if (std::shared_ptr<FaceMask::Producer> prevFace =
									std::atomic_exchange(&st->face, std::shared_ptr<FaceMask::Producer>()))
								{
									FaceMask::Retire(std::move(prevFace));
								}
								if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
									b->threads.Stop();
							}
							Hub::ExtensionHub::Instance().NotePendingOriginalDrain(f.host);
						}
					}
					break;
				}
				if (const RE::AppliedVpvSections* sections = static_cast<const RE::AppliedVpvSections*>(f.appliedSections))
				{
					// CORE-3: the renderer's own [vpv.skeleton] values, not a re-read of the file; cached for every later reconcile.
					const Settings applied = Skeleton::ParseSection(sections->skeleton);
					Reconcile(f.host, f.code != 0 ? 1 : 0, true, &applied);   // code != 0: the Original pathway
				}
				else
					Reconcile(f.host, f.code != 0 ? 1 : 0, true, nullptr, true);   // no sections delivered: the file fallback, read once
				PublishLookAheadWalk(f.host, f.value);   // change-only CAS no-op normally; preserves f.value if Reconcile recycled a dead-renderer HostState
				break;
			}
			case RE::Lifecycle::QueueDepth:
			{
				// The render-ahead term (the host's one generic call at the render-ahead plan block, every planned frame): frames the plan keeps ahead
				// of the present. Only while this renderer's lane is on; PublishRenderAhead is change-only (a compare-and-swap that leaves the other terms).
				// QKP B: also for a renderer whose memo exists without the lane (the window needs R whatever the lane does).
				const std::shared_ptr<HostRecord> rec = records_.Find(f.host);
				const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
				const std::shared_ptr<MemoHost> mhq = rec ? std::atomic_load(&rec->memo) : nullptr;
				if ((st && st->active.load(std::memory_order_acquire)) || mhq)
				{
					if (f.value >= 0.0)   // NaN and negative: the host has no value (no source period): unwired, never an old number
					{
						PublishRenderAhead(f.host, f.value);
						const uint64_t nowQ = nowUs_();
						if (st)
							st->lastQueueDepthUs.store(nowQ, std::memory_order_relaxed);
						if (mhq)
							mhq->lastQueueDepthUs.store(nowQ, std::memory_order_relaxed);
					}
					else
						UnpublishRenderAhead(f.host);
				}
				break;
			}
			case RE::Lifecycle::GpuReleased:
			case RE::Lifecycle::Shutdown:
			{
				if (f.host != nullptr)
				{
					const std::shared_ptr<HostRecord> rec = records_.Find(f.host);
					if (rec)
					{
						{
							std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
							rec->pendingReconcile = HostRecord::PendingSettingsReconcile();
							rec->pendingReconcileFlag.store(false, std::memory_order_release);
						}
						// P-04 strict 4-step teardown order (FIX3-D7):
						// Step 1: clear plGpu and X2 hooks FIRST so no concurrent off-thread MemoHostOf can attach the dying pl_gpu
						// and no seal observer / live fill can fire during teardown.
						rec->plGpu.store(nullptr, std::memory_order_release);
						std::atomic_store(&rec->sealObserver, std::shared_ptr<const IExternalDemand::SealObserver>());
						std::atomic_store(&rec->externalLiveFill, std::shared_ptr<const IExternalDemand::ExternalLiveFill>());
						// Step 2: detach memo GPU spots BEFORE Teardown so memo-retained GPU pins (e.g. kCodingEvidence P16
						// historyFrames = 2) drop while RegionStatsKernel::Release(gpu) can still destroy them cleanly on live pl_gpu.
						{
							std::lock_guard<std::mutex> lock(ownerFillsMutex_);
							if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo))
								DetachMemoGpu(*mh, true);     // R2 + H-02: memo GPU spots & owner textures go while the device lives
						}
						// Step 3: join worker bundle & release dispatcher while rec->d3d11Device is still readable.
						if (const std::shared_ptr<HostState> st = std::atomic_load(&rec->lane))
						{
							// CB-C-3: the next GpuCreated builds a new HostState and hooks the seal again, so drop this cycle's hooks by name
							// (the weak references would otherwise pile up one provider + subscriber per cycle).
							if (st->sealHooked)
								if (const std::shared_ptr<Resync::HostResync> hr = Resync::ResyncExtension::LookupFor(f.host))
								{
									hr->seal.RemoveProvider(kName);
									hr->seal.Unsubscribe(kName);
								}
							Teardown(st, false, true);
						}
					}
					// Step 4: drop unified HostRecord slot, external demand, and raiseSeen_ LAST (externalErasures_ kept bounded, never erased here).
					records_.Remove(f.host, true);
				}
				if (f.kind == RE::Lifecycle::Shutdown && !FaceMask::ShutdownReaper(std::chrono::milliseconds(2000)))   // bounded; never from DllMain
					DebugLog::Log("Skeleton: a retired face detector was still busy 2000 ms into Shutdown; its reaper thread keeps running (counted in the faces status)");
				if (f.kind == RE::Lifecycle::Shutdown && !VpWarmupReaper::ShutdownReaper(std::chrono::milliseconds(2000)))   // bounded; never from DllMain
					DebugLog::Log("Skeleton: a retired shader warm-up worker was still busy 2000 ms into Shutdown; its reaper thread keeps running");
				if (f.host != nullptr)
				{
					EraseExternal(f.host);   // a renderer recreated at this address never inherits the old one's external demand
					// 15c-c8 + P-11: with the demand goes its raise of the store & FrameSeal; erasing raiseSeen_ keeps multi-host churn O(active hosts).
					VpFrameAnalysis::SourceFrameTap::SetStoreDemand(f.host, false, std::string());
					Resync::ResyncExtension::SetSealDemand(f.host, false);
					VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(f.host);
					VpSkeleton::SceneRecordReader::ClearCaptureSequences(f.host);
					EraseRaiseSeen(f.host);
				}
				break;
			}
			default:
				break;
			}
		}

		// Reads the settings and brings this renderer's state in line: build, update or tear down.
		void SkeletonModule::Reconcile(const void* host, int originalFlag, bool onRenderThread, const Settings* applied, bool refreshFile)
		{
			std::shared_ptr<HostRecord> rec = records_.Find(host);
			std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			if (st && st->ownerGen != VpFrameAnalysis::SourceFrameTap::Generation(host))
			{
				// A new renderer at the address of one that died without GpuReleased (a failed device create):
				// the old state's seal hooks, tap and lane belong to the dead one.
				// LOW-1: drop the recycled state's FrameSeal provider & subscriber before tearing down so dead
				// weak-ptr entries never duplicate across startup / address-reuse cycles.
				if (st->sealHooked)
				{
					if (const std::shared_ptr<Resync::HostResync> hr = Resync::ResyncExtension::LookupFor(host))
					{
						hr->seal.RemoveProvider(kName);
						hr->seal.Unsubscribe(kName);
					}
					st->sealHooked = false;
				}
				// P-04: NEVER call records_.Remove(host, true) here — rec may already hold the newly recycled
				// renderer's plGpu, d3d11Device, renderTid, queueBits, and MemoHost from GpuCreated.
				Teardown(st, false, false);   // the dead renderer's device objects are not ours to destroy
				{
					std::lock_guard<std::mutex> lock(ownerFillsMutex_);   // T-AR3 / C2-GATE-SHOULD-ADV: lock BEFORE loading memo so MemoHostOf cannot slip between them
					if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rec->memo))
					{
						// GF-P2b E2: only the DEAD renderer's device goes. A device on the host's current pl_gpu was attached by this renderer's
						// GpuCreated (which abandons any older device first, audit S3): the store registering at the first SettingsApplied after it
						// moves the tap generation and lands here, and detaching that device would leave the new renderer without one (never
						// re-attached: every GPU owner fill would decline). A later GpuCreated still abandons a device it finds.
						mh->activeMemoSealSeq.store(0, std::memory_order_release);
						const void* currentGpu = rec->plGpu.load(std::memory_order_acquire);
						if (!(mh->gpuDevice && currentGpu != nullptr && mh->gpuDevice->OwnerGpu() == currentGpu))
							DetachMemoGpu(*mh, false);   // R2: nor are its owner textures (forgotten, counted)
					}
				}
				std::atomic_store(&rec->lane, std::shared_ptr<HostState>());
				std::atomic_store(&rec->sealObserver, std::shared_ptr<const IExternalDemand::SealObserver>());
				std::atomic_store(&rec->externalLiveFill, std::shared_ptr<const IExternalDemand::ExternalLiveFill>());
				EraseExternal(host);          // nor is its external demand (declared for the dead renderer)
				ClearCachedSettings(host);    // CORE-3: nor are its settings (a new renderer at this address applies its own)
				st.reset();
			}
			Settings s;
			std::string cachedProblem;
			const bool fromCache = applied == nullptr && !refreshFile && CachedSettings(host, s, cachedProblem);
			if (applied)
			{
				s = *applied;
				StoreSettings(host, s, std::string());
			}
			else if (!fromCache)
			{
				// VPV-FALLBACK skeleton-settings-file: no applied sections were delivered (tests, standalone): the file is read ONCE and
				// cached; later reconciles reuse it, so a later edit of the file is never applied except by the next SettingsApplied.
				DebugLog::Log("Skeleton: settings read from the configuration file (no applied sections delivered)");
				ConfigFile loadedConfig;
				std::string sidecarErr;
				bool configOk = false;
				if (loader_)
				{
					ConfigFile rawConfig;
					configOk = loader_(rawConfig) &&
						Vpv::SidecarConfig::LoadEffective(rawConfig, loadedConfig, nullptr, &sidecarErr);
				}
				else
				{
					configOk = Skeleton::LoadDefaultEffective(loadedConfig, &sidecarErr);
				}
				s = configOk ? Skeleton::Parse(loadedConfig) : Settings();
				if (!configOk && !sidecarErr.empty())
					cachedProblem = sidecarErr;
				StoreSettings(host, s, cachedProblem);
			}
			if (originalFlag >= 0)
				s.originalPathway = originalFlag != 0;   // the renderer's own word beats the file
			else if (fromCache && RecordedPathway(host) >= 0)
				s.originalPathway = RecordedPathway(host) != 0;   // the word it last gave at SettingsApplied
			if (!cachedProblem.empty() && !s.originalPathway)
			{
				// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed
				DebugLog::Log("Skeleton: vpv.cfg rejected (fail-closed): %s", cachedProblem.c_str());
				s.laneProblems.push_back(cachedProblem);
			}
			// GF-P2b S1 (ADR-0019: Original == Bill, zero cost): a live switch to the Original pathway ends the renderer's memo too. MemoHostOf
			// returns an existing memo before its Original check, so a kept memo would still be sealed, windowed, planned (card query) and
			// shown on the status lines. Its device goes while it lives (as at GpuReleased), then rec->memo is cleared (preserving rec's
			// d3d11Device/plGpu/renderTid for a possible live switch back to VP-V); MemoHostOf(false) is then null and every memo-host site is inert.
			const bool originalNow = originalFlag >= 0 ? originalFlag != 0 : Hub::ExtensionHub::Instance().OriginalPathway(host);
			if (originalNow)
			{
				// S1 P-L1: acquire ownerFillsMutex_ before loading/clearing memo so a concurrent MemoHostOf cannot attach after Reconcile checks.
				std::lock_guard<std::mutex> memoLock(ownerFillsMutex_);
				if (const std::shared_ptr<HostRecord> rOrig = records_.Find(host))
				{
					std::atomic_store(&rOrig->sealObserver, std::shared_ptr<const IExternalDemand::SealObserver>());
					std::atomic_store(&rOrig->externalLiveFill, std::shared_ptr<const IExternalDemand::ExternalLiveFill>());
					if (const std::shared_ptr<MemoHost> mh = std::atomic_load(&rOrig->memo))
					{
						DetachMemoGpu(*mh, true);
						std::atomic_store(&rOrig->memo, std::shared_ptr<MemoHost>());
					}
				}
			}
			// 15c-c8 (coordinator ruling 2026-11-15; the TD fill rule's shape, core/AdmissionTable.h Admit, removed owner Q1 2026-12-05:
			// a product TD OFF still filled FOR the
			// active consumer that depends on it): a registered consumer that needs the lane's results RAISES the effective lane mode to On (the
			// least that serves it: Shadow's results are not used) and the frame-analysis store that feeds the lane, while it is registered.
			// The configured value stays as read (shown beside the raise); never in the Original pathway (the renderer's word, also the one it
			// last reported, so a GpuCreated reconcile with no word cannot raise there). The version is read first: a declaration made while
			// this runs moves it again and the next Begin reconciles once more.
			const uint64_t raiseVer = raiseVersion_.load(std::memory_order_acquire);
			const bool raiseBlocked = s.originalPathway || originalNow || RecordedPathway(host) == 1;
			if (raiseBlocked)
				s.originalPathway = true;   // W6-1 (S-3a): Original stays off across GpuCreated/Reconcile even with analysis_lane=on
			const std::string raise = raiseBlocked ? std::string() : RaiseReasonOf(host);
			const bool raisedWantsGpu = !raiseBlocked && RaisingWantsGpuOf(host);
			std::string laneRaise;
			const LaneSettings::Mode configuredMode = s.lane.mode;
			if (!raise.empty() && s.lane.mode != LaneSettings::Mode::On)
			{
				s.lane.mode = LaneSettings::Mode::On;
				laneRaise = raise;
			}
			// P-11 (S-3a): demand-raise the frame-analysis store and shared FrameSeal whenever the lane is wanted on VP-V
			// (zero [vpv] config key flips; strictly inert on Original pathway and when analysis_lane=off with no raising consumer).
			const bool laneActive = !raiseBlocked && s.LaneWanted();
			const std::string storeReason = !raise.empty() ? raise : (laneActive ? std::string("analysis_lane") : std::string());
			VpFrameAnalysis::SourceFrameTap::SetStoreDemand(host, laneActive, storeReason);
			Resync::ResyncExtension::SetSealDemand(host, laneActive, onRenderThread);
			NoteRaiseApplied(host, raiseVer, raise, raisedWantsGpu);
			if (!s.LaneWanted())
			{
				SyncChromaAheadDemand(host, nullptr, true);
				if (st)
					Teardown(st, false);
				// An unreadable key is shown, never ignored: the only thing an otherwise-off module ever says.
				if (!s.originalPathway && !s.laneProblems.empty())
				{
					if (!st)
					{
						if (!rec)
							rec = RecordOf(host, true);
						if (!rec)
							return;
						st = std::make_shared<HostState>(host);
						std::atomic_store(&rec->lane, st);
					}
					std::string problems;
					for (const std::string& p : s.laneProblems)
						problems += (problems.empty() ? "" : "; ") + p;
					{
						std::lock_guard<std::mutex> lock(st->statusMutex);
						st->fallbackLines.clear();
						const FallbackCatalog::Decision d = FallbackCatalog::SkeletonKeys(problems);
						st->fallbackLines.push_back(d.id + ": " + d.reason);
					}
					st->reporting.store(true, std::memory_order_release);
				}
				return;
			}
			if (!st)
			{
				if (!rec)
					rec = RecordOf(host, true);
				if (!rec)
				{
					// The table holds sixteen renderers; without a slot there is no state to show this on.
					DebugLog::Log("Skeleton: host table full; the analysis lane stays off for this renderer");
					return;
				}
				st = std::make_shared<HostState>(host);
				std::atomic_store(&rec->lane, st);
			}
			st->settings = s;
			st->faceWanted.store(s.FaceWanted(), std::memory_order_release);
			st->tapRingWanted.store(s.TapRingWanted(), std::memory_order_release);
			st->laneRaise = laneRaise;               // 15c-c8 + W23-4p: before UpdateDispatcher
			st->raisedWantsGpu = raisedWantsGpu;
			st->configuredLaneMode = configuredMode;
			// P10 D5: the source ring is fed only while the lane runs with lane_tap_source = auto (Original: cpu, never fed).
			if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host))
				capture->sourceRing.SetWanted(s.TapRingWanted());
			else if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host))
			{
				if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
					ring->SetWanted(s.TapRingWanted());
			}
			const std::shared_ptr<MemoHost> mhSync = MemoEntryOf(host);
			SyncChromaAheadDemand(host, mhSync ? mhSync->memo.get() : nullptr, !s.TapRingWanted());
			st->gpu = static_cast<pl_gpu>(rec->plGpu.load(std::memory_order_acquire));   // const pl_gpu_t*
			UpdateDispatcher(*st);
			st->settingsGen.fetch_add(1, std::memory_order_relaxed);
			const bool wasActive = st->active.load(std::memory_order_acquire);
			// The shared seal: hooked once per renderer (a FrameSeal cannot drop a provider or subscriber).
			if (!st->sealHooked)
			{
				if (const std::shared_ptr<Resync::HostResync> hr = Resync::ResyncExtension::LookupFor(host))
				{
					VpSeal::FrameSeal* seal = &hr->seal;
					const std::weak_ptr<HostState> weak = st;
					// HIGH-3b: SkeletonModule binds seal->Current() directly in Begin() and never calls Indicator::Register,
					// so its era-change hook passes registersIndicatorReaders = false (never trips false resync_seal).
					// A demand-raised analysis_lane=off activation after Frame 1 also does not latch sealLateHook.
					const bool demandRaised = !st->laneRaise.empty();
					st->sealLateHook = !demandRaised && seal->Seals() > 0;   // explicitly switched on after the first frame: shown
					seal->AddProvider(kName, [weak, this, host](const std::shared_ptr<VpIndicator::Indicator>& ind) {
						if (const std::shared_ptr<HostState> s2 = weak.lock())
						{
							if (const std::shared_ptr<Bundle> b = std::atomic_load(&s2->bundle))
								b->lane.BindIndicator(ind);
							// G0 S4: a new resync era (era >= 2) is a discontinuity: the renderer's memo spots are released (Clear).
							// Era 1 is the initial startup Indicator bind (for example when P-11 demand-raises the seal on frame 1 after
							// ResyncExtension::OnFrame already ran), not a resync discontinuity; clearing on era 1 wipes valid frame-1
							// cached products (such as P1 matcher pyramid keepFrames=1).
							const std::shared_ptr<Resync::HostResync> curHr = Resync::ResyncExtension::LookupFor(host);
							if (!curHr || curHr->seal.Eras() > 1u)
							{
								s2->queueDiscontinuityGen.fetch_add(1u, std::memory_order_acq_rel);
								std::atomic_thread_fence(std::memory_order_seq_cst);
								if (const std::shared_ptr<Bundle> rb = std::atomic_load(&s2->bundle))
									rb->lane.ClearCarried();
								s2->pendingCarryEpoch.store(0u, std::memory_order_release);
								s2->pendingCarryDiscGen.store(0u, std::memory_order_release);
								if (const std::shared_ptr<Bundle> pb = std::atomic_exchange(&s2->pendingCarryBundle, std::shared_ptr<Bundle>()))
									pb->lane.ClearCarried();
								s2->queueDiscontinuityDone.fetch_add(1u, std::memory_order_release);
								s2->resetSparePending.store(true, std::memory_order_release);
								s2->resetActiveRenderSeqPending.store(true, std::memory_order_release);
								if (const std::shared_ptr<FaceMask::Producer> fp = std::atomic_load(&s2->face))
									fp->Reset();
								if (const std::shared_ptr<MemoHost> mhq = MemoEntryOf(host))
								{
									mhq->activeMemoSealSeq.store(0, std::memory_order_release);
									mhq->lastPresentedSeq.store(0, std::memory_order_release);
									mhq->resetPresentLag.store(true, std::memory_order_release);
									mhq->memo->Clear();
								}
								VpUnit::CodingEvidence::GpuRegistry::Instance().ClearHost(host);
							}
						}
					}, /*registersIndicatorReaders=*/false);
					seal->Subscribe(kName, [weak](const std::shared_ptr<VpIndicator::Indicator>&, uint64_t seq, VpIndicator::CounterMask changed) {
						if (const std::shared_ptr<HostState> s2 = weak.lock())
							if (const std::shared_ptr<Bundle> b = std::atomic_load(&s2->bundle))
								b->lane.OnSealed(seq, changed);
					});
					st->sealHooked = true;
				}
			}
			st->active.store(true, std::memory_order_release);
			if (!wasActive || !VpFrameAnalysis::SourceFrameTap::Wants(host))   // the tap is also re-registered when it was lost
			{
				st->frames = 0;
				st->lastBeginUs = 0;
				st->periodMs = 0.0;
				const std::weak_ptr<HostState> weak = st;
				VpFrameAnalysis::SourceFrameTap::Register(host, [weak](const SourceFrameView& v) {
					if (const std::shared_ptr<HostState> s2 = weak.lock())
						OnSource(*s2, v);
				});
				st->tapOn = true;
			}
			ApplyFace(*st, s.FaceWanted());   // brief C: face.mask on / off (default off registers nothing)
			if (!st->sealHooked)
				st->waiting = "waiting: no resync seal for this renderer (resync_event=on required)";
			st->shownBundle = !st->shownBundle;   // force a refresh
			Refresh(*st);
		}

		// brief C (face.mask): on = one producer per renderer (its own worker; the detector opens on that worker at the first frame),
		// the tap sink "face" and the owner fill of kFaceMask in the renderer's memo (replaced, so a re-apply keeps one fill); off =
		// all three removed (the worker is retired: stopped here, joined by the reaper thread).
		// The registration result is shown (FaceMask::StatusDecision), never silent.
		void SkeletonModule::ApplyFace(HostState& st, bool wanted)
		{
			const void* host = st.host;
			const std::shared_ptr<VpSkeleton::SkeletonMemo> memo = MemoHostOf(host, wanted);
			if (!wanted)
			{
				if (st.faceTapOn)
				{
					VpFrameAnalysis::SourceFrameTap::Unregister(host, FaceMask::kTapSinkName);
					st.faceTapOn = false;
				}
				if (st.faceRegistered && memo)
					memo->UnregisterOwnerFill(VpSkeleton::kFaceMask, VpSkeleton::AcquireForm::Cpu, FaceMask::kUnitPath);
				st.faceRegistered = false;
				st.faceRegistrationWhy.clear();
				std::shared_ptr<FaceMask::Producer> prev = std::atomic_exchange(&st.face, std::shared_ptr<FaceMask::Producer>());
				if (prev)
					FaceMask::Retire(std::move(prev));   // stop signalled here; the reaper thread joins the worker (a detector stuck in Open never stalls this one)
				return;
			}
			// D7: the detector runs on the renderer's adapter only. A changed LUID (renderer rebuilt on another adapter, or the device
			// appeared after the first apply) recreates the producer; an unknown LUID is shown by the detector as a visible absence.
			const uint64_t luid = RenderAdapterLuid(D3d11DeviceOf(host));
			std::shared_ptr<FaceMask::Producer> prod = std::atomic_load(&st.face);
			if (prod && prod->Config().adapterLuid != luid)
			{
				if (st.faceTapOn)
				{
					VpFrameAnalysis::SourceFrameTap::Unregister(host, FaceMask::kTapSinkName);
					st.faceTapOn = false;
				}
				std::atomic_store(&st.face, std::shared_ptr<FaceMask::Producer>());
				// Retired, not joined: a detector stuck in Open must not stall the render thread. The old owner fill holds its own shared_ptr
				// (valid until ReplaceOwnerFill below swaps it in this call); the stopped producer answers pending / declines meanwhile.
				FaceMask::Retire(std::move(prod));
				prod.reset();
			}
			// An open that failed only because the adapter was unknown / not found (LUID unchanged) is retried here, at each reconcile
			// (not per frame); the absence stays visible until an open succeeds.
			if (prod && prod->NeedsReopen())
				prod->Reopen(luid);
			if (!prod)
			{
				FaceMask::DetectorConfig cfg;
				cfg.backend = FaceMask::Backend::DirectMl;
				cfg.adapterLuid = luid;
				prod = std::make_shared<FaceMask::Producer>(cfg, true, faceDetectorFactory_);
				std::atomic_store(&st.face, prod);
			}
			if (!st.faceTapOn)
			{
				const std::weak_ptr<FaceMask::Producer> weak = prod;
				VpFrameAnalysis::SourceFrameTap::Register(host, FaceMask::kTapSinkName, [weak](const SourceFrameView& v) {
					if (const std::shared_ptr<FaceMask::Producer> p = weak.lock())
						p->Offer(v);
				});
				st.faceTapOn = true;
			}
			if (!memo)
			{
				st.faceRegistered = false;
				st.faceRegistrationWhy = "no memo for this renderer";
				return;
			}
			const VpSkeleton::SkeletonMemo::Registration r =
				memo->ReplaceOwnerFill(VpSkeleton::kFaceMask, VpSkeleton::AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(prod));
			st.faceRegistered = r == VpSkeleton::SkeletonMemo::Registration::Registered || r == VpSkeleton::SkeletonMemo::Registration::Replaced;
			st.faceRegistrationWhy = r == VpSkeleton::SkeletonMemo::Registration::NotOwner ? "not the catalog's owner unit"
				: r == VpSkeleton::SkeletonMemo::Registration::NotInCatalog ? "kFaceMask is not in the product catalog"
				: r == VpSkeleton::SkeletonMemo::Registration::BadDefaults ? "bad default variant"
				: r == VpSkeleton::SkeletonMemo::Registration::AlreadyRegistered ? "already registered" : "";
		}

		void SkeletonModule::Teardown(const std::shared_ptr<HostState>& st, bool releaseSlot, bool gpuAlive)
		{
			if (!st)
				return;
			const void* host = st->host;
			st->active.store(false, std::memory_order_release);
			st->reporting.store(false, std::memory_order_release);
			st->faceWanted.store(false, std::memory_order_release);
			st->tapRingWanted.store(false, std::memory_order_release);
			if (st->activeRenderSeq != 0)
			{
				if (const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle))
					b->lane.OnFrameRetired(st->activeRenderSeq, 0u);
				st->activeRenderSeq = 0;
			}
			st->lastAfterRenderSeq = 0;
			st->chromaAheadActive.store(false, std::memory_order_release);
			if (const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host))
			{
				capture->sourceRing.SetChromaAheadWanted(false);
				capture->sourceRing.SetWanted(false);   // no reader: the ring clears (its references drop at the next Begin)
			}
			if (const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host))
			{
				feed->SetChromaAheadWanted(false);
				if (auto* ring = dynamic_cast<Vpv::Capture::SourceRing*>(feed.get()))
					ring->SetWanted(false);
			}
			if (st->tapOn)
			{
				VpFrameAnalysis::SourceFrameTap::Unregister(host);
				st->tapOn = false;
			}
			ApplyFace(*st, false);   // brief C: the face producer is retired with the lane (stop signalled here; the reaper thread joins it)
			if (st->engine != nullptr && gpuAlive && st->fitWantedPushed)
				st->engine->SetCameraFitWanted(false);   // the engine is still valid at GpuReleased / Shutdown; not for a dead renderer's address
			const std::shared_ptr<P2LaneFeed> prevFeed = std::atomic_load(&st->p2Feed);
			if (prevFeed && st->engine != nullptr && gpuAlive)
				st->engine->SetP2PublishSink(nullptr);   // returns only when no sink call is in flight: the feed may go after this
			std::atomic_store(&st->p2Feed, std::shared_ptr<P2LaneFeed>());
			st->engine = nullptr;
			st->fitWantedPushed = false;
			st->feedNeeded = false;
			st->wantsCameraFit = false;
			st->laneRaise.clear();   // 15c-c8 (the store demand is Reconcile's / GpuReleased's: a torn-down lane may still be raised again)
			st->raisedWantsGpu = false;
			st->entranceLiveDriven.store(false, std::memory_order_release);
			st->shownEntranceLiveDriven = false;
			st->haveDisplayFacts = false;
			st->feedRingCount = 0;
			// W23-SK-H4: clear spare-slot state and budget on teardown / switch to Original so zero stale budget survives.
			st->spare.Reset();
			st->spare.SetBudget(0.0, 0.0);
			st->budgetFeed.SetDeclaredSliceMs(0.0);
			st->budgetFeed.ResetSource();
			st->resetSparePending.store(false, std::memory_order_release);
			// W4-1 / G3: clear overload arbiter state on teardown / switch to Original.
			st->overload.Reset();
			st->tdFullTier = 0;
			st->lastOverloadSeq = 0;
			st->shownOverloadStep = VpSkeleton::OverloadStep::None;
			st->shownOverloadFillLine.clear();
			st->lastOverloadFillNotice.clear();
			StopBundle(*st);
			ReleaseDispatcher(*st, gpuAlive);   // 70b G5: the GPU textures go with the lane (GpuReleased / switched off)
			{
				std::lock_guard<std::mutex> lock(st->pendingMutex);
				st->pending.clear();
			}
			{
				std::lock_guard<std::mutex> lock(st->dropMutex);
				st->resetLaneRingPending.store(false, std::memory_order_release);
				st->drops.clear();
			}
			{
				std::lock_guard<std::mutex> lock(st->statusMutex);
				st->fallbackLines.clear();
				st->oneLine.clear();
				st->fullText.clear();
			}
			st->waiting.clear();
			st->srcW.store(0, std::memory_order_relaxed);
			st->srcH.store(0, std::memory_order_relaxed);
			if (releaseSlot)
				if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
					std::atomic_store(&rec->lane, std::shared_ptr<HostState>());   // the seal hooks hold weak references: they become no-ops
		}

		// =========================================================================
		// 8. External Demand, Dither-Need GPU Inputs & Engine Feed Queries
		// =========================================================================
		// (SK-W stage D)
		void SkeletonModule::SetExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>& publishedOutside)
		{
			SetRaisingExternalDemandWithAhead(host, owner, consumers, publishedOutside, std::string(), 0u, nullptr);   // a plain declaration raises nothing
		}

		void SkeletonModule::SetRaisingExternalDemand(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>& publishedOutside, const std::string& reason)
		{
			SetRaisingExternalDemandWithAhead(host, owner, consumers, publishedOutside, reason, 0u, nullptr);
		}

		const char* SkeletonModule::InternAheadConsumerLocked(const char* explicitName, const std::string& fallbackReason) const
		{
			std::string key;
			if (explicitName != nullptr && explicitName[0] != '\0')
				key = explicitName;
			else if (!fallbackReason.empty())
				key = fallbackReason;
			else
				return "external consumer";
			const auto existing = internedAheadNames_.find(key);
			if (existing != internedAheadNames_.end())
				return existing->c_str();
			constexpr size_t kMaxInternedAheadNames = kMaxExternalErasures;
			if (internedAheadNames_.size() >= kMaxInternedAheadNames)
				return "external consumer";
			return internedAheadNames_.insert(std::move(key)).first->c_str();
		}

		void SkeletonModule::CollectExternalAheadDemands(const void* host, std::vector<VpSkeleton::AheadDemand>& out) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const ExternalEntry& e : external_)
			{
				if (e.host == host && e.aheadNeed > 0u)
				{
					VpSkeleton::AheadDemand ad;
					ad.need = e.aheadNeed;
					ad.consumer = (e.aheadBy != nullptr && e.aheadBy[0] != '\0') ? e.aheadBy : "external consumer";
					out.push_back(ad);
				}
			}
		}

		bool SkeletonModule::HasExternalAheadChromaConsumer(const void* host) const
		{
			auto namesAlwaysChromaAhead = [](const char* s) -> bool {
				if (s == nullptr || s[0] == '\0')
					return false;
				const std::string v(s);
				return v == "temporal detail" || v == "entrance B-ahead";
			};
			auto namesFastObjects = [](const char* s) -> bool {
				if (s == nullptr || s[0] == '\0')
					return false;
				const std::string v(s);
				return v.find("fast objects") == 0u;
			};
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const ExternalEntry& e : external_)
			{
				if (e.host != host)
					continue;
				const bool entryAhead = e.aheadNeed > 0u;
				bool hasConsumerProducts = false;
				for (const VpSkeleton::ConsumerDecl& c : e.consumers)
				{
					if (c.count > 0u)
					{
						hasConsumerProducts = true;
						break;
					}
				}
				if (entryAhead && (namesAlwaysChromaAhead(e.aheadBy) || namesAlwaysChromaAhead(e.raise.c_str())))
					return true;
				if (entryAhead && !hasConsumerProducts && (namesFastObjects(e.aheadBy) || namesFastObjects(e.raise.c_str())))
					return true;
				for (const VpSkeleton::ConsumerDecl& c : e.consumers)
				{
					const bool consumerAhead = entryAhead || c.aheadDepth > 0u;
					if (!consumerAhead)
						continue;
					if (namesAlwaysChromaAhead(c.name) || (c.count == 0u && namesFastObjects(c.name)))
						return true;
					const bool isFo = namesFastObjects(c.name) || namesFastObjects(e.aheadBy) || namesFastObjects(e.raise.c_str());
					for (uint8_t k = 0; k < c.count && k < VpSkeleton::kMaxConsumes; ++k)
					{
						const VpSkeleton::ProductId pid = c.consumes[k].product;
						if (pid == VpSkeleton::kP6EntranceAhead || pid == VpSkeleton::kP10cGrainSplitChroma ||
							(isFo && pid == VpSkeleton::kP13SourceRing))
						{
							return true;
						}
					}
				}
			}
			return false;
		}

		void SkeletonModule::SyncChromaAheadDemand(const void* host, const VpSkeleton::SkeletonMemo* memo, bool originalOrOff) const
		{
			if (host == nullptr)
				return;
			const std::shared_ptr<Vpv::Capture::HostEntry> capture = Vpv::Capture::Find(host);
			const std::shared_ptr<VpSkeleton::ISourceRingFeed> feed = VpSkeleton::SourceRingFeeds::Find(host);
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const bool pathwayDisallows = originalOrOff ||
				Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host) ||
				RecordedPathway(host) == 1 ||
				(st && st->active.load(std::memory_order_acquire) && !st->tapRingWanted.load(std::memory_order_acquire));
			const bool captureDisallows = (capture != nullptr) && !capture->sourceRing.Wanted();
			const bool ringWanted = capture ? capture->sourceRing.Wanted() : (feed != nullptr);
			if (pathwayDisallows || captureDisallows || !ringWanted)
			{
				if (st)
					st->chromaAheadActive.store(false, std::memory_order_release);
				if (capture)
					capture->sourceRing.SetChromaAheadWanted(false);
				if (feed)
					feed->SetChromaAheadWanted(false);
				return;
			}
			bool memoHasChromaAhead = false;
			if (memo != nullptr && memo->HasAheadDemands())
			{
				for (const VpSkeleton::SkeletonMemo::AheadDemand& d : memo->ActiveAheadDemands())
				{
					if (d.depth > 0u && (d.id == uint16_t(VpSkeleton::kP6EntranceAhead) ||
						d.id == uint16_t(VpSkeleton::kP10cGrainSplitChroma)))
					{
						memoHasChromaAhead = true;
						break;
					}
				}
			}
			bool graphHasChromaAhead = false;
			if (!memoHasChromaAhead && st)
			{
				if (const std::shared_ptr<Bundle> bCur = std::atomic_load(&st->bundle))
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = bCur->lane.State())
						if (ls->graph.valid)
							for (const VpSkeleton::Node& n : ls->graph.nodes)
								if (n.id == VpSkeleton::kP10cGrainSplitChroma && n.lead > 0)
								{
									graphHasChromaAhead = true;
									break;
								}
			}
			const bool hasAheadChromaConsumer = memoHasChromaAhead || graphHasChromaAhead || HasExternalAheadChromaConsumer(host);
			if (st)
				st->chromaAheadActive.store(hasAheadChromaConsumer, std::memory_order_release);
			if (capture)
				capture->sourceRing.SetChromaAheadWanted(hasAheadChromaConsumer);
			if (feed)
				feed->SetChromaAheadWanted(hasAheadChromaConsumer);
		}

		// 15c-c8 + OD:1125: the one entry writer. A raising entry (non-empty reason with a consumer) also moves raiseVersion_, so the host's next Begin
		// reconciles its effective lane / store (render thread); a plain entry replacing a raising one withdraws the raise the same way.
		// Optional `aheadNeed` (> 0 when consumers is non-empty) feeds QueueWindow::DeriveWindow while preserving K#10's zero-alloc fast path when 0.
		void SkeletonModule::SetRaisingExternalDemandWithAhead(const void* host, const void* owner, const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>& publishedOutside, const std::string& reason,
			uint16_t aheadNeed, const char* aheadConsumer)
		{
			bool aheadMoved = false;
			{
			std::lock_guard<std::mutex> lock(externalMutex_);
			ExternalEntry* entry = nullptr;
			for (ExternalEntry& e : external_)
				if (e.host == host && e.owner == owner)
					entry = &e;
			if (entry == nullptr)
			{
				ExternalEntry e;
				e.host = host;
				e.owner = owner;
				external_.push_back(std::move(e));
				entry = &external_.back();
			}
			const bool wasRaising = RaisingLocked(*entry);
			const std::string wasReason = entry->raise;
			const bool wasWantsGpu = wasRaising && std::any_of(entry->consumers.begin(), entry->consumers.end(), ReadsGpuProduct);
			const bool wasAhead = entry->aheadNeed > 0u;
			const uint16_t prevAheadNeed = entry->aheadNeed;
			const std::string prevAheadBy = entry->aheadBy;
			uint16_t maxDeclAhead = 0;
			const char* maxDeclBy = nullptr;
			for (const VpSkeleton::ConsumerDecl& c : consumers)
			{
				if (c.count > 0u && c.aheadDepth > maxDeclAhead)
				{
					maxDeclAhead = c.aheadDepth;
					if (c.name != nullptr && c.name[0] != '\0')
						maxDeclBy = c.name;
				}
				else if (c.count > 0u && c.aheadDepth > 0u && c.aheadDepth == maxDeclAhead && maxDeclBy == nullptr
					&& c.name != nullptr && c.name[0] != '\0')
				{
					maxDeclBy = c.name;
				}
			}
			const uint16_t effectiveAhead = consumers.empty() ? uint16_t(0) : (std::max)(aheadNeed, maxDeclAhead);
			const char* const effectiveBy = (aheadConsumer != nullptr && aheadConsumer[0] != '\0') ? aheadConsumer : maxDeclBy;
			entry->consumers = consumers;
			entry->products = publishedOutside;
			entry->raise = reason;
			entry->aheadNeed = effectiveAhead;
			entry->aheadBy = effectiveAhead > 0u ? InternAheadConsumerLocked(effectiveBy, reason) : "";
			const bool nowAhead = entry->aheadNeed > 0u;
			aheadMoved = (prevAheadNeed != entry->aheadNeed) || (prevAheadBy != entry->aheadBy);
			if (nowAhead && !wasAhead)
				externalAheadCount_.fetch_add(1u, std::memory_order_release);
			else if (wasAhead && !nowAhead)
				externalAheadCount_.fetch_sub(1u, std::memory_order_release);
			const bool nowRaising = RaisingLocked(*entry);
			const bool nowWantsGpu = nowRaising && std::any_of(entry->consumers.begin(), entry->consumers.end(), ReadsGpuProduct);
			externalVersion_.fetch_add(1, std::memory_order_release);
			if (wasRaising != nowRaising || (wasRaising && wasReason != reason) || wasWantsGpu != nowWantsGpu)
				raiseVersion_.fetch_add(1, std::memory_order_release);
			}
			if (host != nullptr)
			{
				const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
				const uint32_t rtid = aheadMoved ? RenderTidOf(host) : 0u;
				if (aheadMoved && mh && mh->memo && mh->memo->Seals() > 0 && rtid != 0u
					&& static_cast<uint32_t>(GetCurrentThreadId()) == rtid)
				{
					DeriveMemoWindow(host, mh, mh->memo->Window().current, LaneStateOf(host), false);
				}
				else
				{
					const bool isOrig = Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host);
					SyncChromaAheadDemand(host, mh ? mh->memo.get() : nullptr, isOrig);
				}
			}
		}

		std::string SkeletonModule::RaiseReasonLocked(const void* host) const
		{
			std::string why;
			for (const ExternalEntry& e : external_)
				if (e.host == host && RaisingLocked(e) && why.find(e.raise) == std::string::npos)
					why += (why.empty() ? "" : ", ") + e.raise;
			return why;
		}

		bool SkeletonModule::RaisingWantsGpuLocked(const void* host) const
		{
			for (const ExternalEntry& e : external_)
				if (e.host == host && RaisingLocked(e))
					for (const VpSkeleton::ConsumerDecl& c : e.consumers)
						if (ReadsGpuProduct(c))
							return true;
			return false;
		}

		bool SkeletonModule::RaisingWantsGpuOf(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			return RaisingWantsGpuLocked(host);
		}

		std::string SkeletonModule::RaiseReasonOf(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			return RaiseReasonLocked(host);
		}

		void SkeletonModule::NoteRaiseApplied(const void* host, uint64_t version, const std::string& applied, bool wantsGpu)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (RaiseSeen& r : raiseSeen_)
				if (r.host == host)
				{
					r.version = version;
					r.applied = applied;
					r.appliedWantsGpu = wantsGpu;
					return;
				}
			RaiseSeen r;
			r.host = host;
			r.version = version;
			r.applied = applied;
			r.appliedWantsGpu = wantsGpu;
			raiseSeen_.push_back(r);
		}

		void SkeletonModule::NotePathway(const void* host, int originalFlag)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (RaiseSeen& r : raiseSeen_)
				if (r.host == host)
				{
					r.originalFlag = originalFlag;
					return;
				}
			RaiseSeen r;
			r.host = host;
			r.originalFlag = originalFlag;
			raiseSeen_.push_back(r);   // version 0: the next Begin reconciles (Reconcile follows this call anyway)
		}

		int SkeletonModule::RecordedPathway(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const RaiseSeen& r : raiseSeen_)
				if (r.host == host)
					return r.originalFlag;
			return -1;
		}

		// Render thread (Begin): a raising declaration made or withdrawn since this host's last Reconcile is applied now. While nothing moved:
		// one atomic load and one short locked scan. A move that leaves this host's raise as it was (another host's demand) only records the
		// version; a real change reconciles with the pathway the renderer last reported (never a raise in the Original pathway).
		void SkeletonModule::ReconcileIfRaiseMoved(const void* host)
		{
			const uint64_t version = raiseVersion_.load(std::memory_order_acquire);
			if (version == 1)
				return;   // no raising declaration was ever made: one atomic load, no lock (the default configuration's cost)
			int flag = -1;
			{
				std::lock_guard<std::mutex> lock(externalMutex_);
				RaiseSeen* seen = nullptr;
				for (RaiseSeen& r : raiseSeen_)
					if (r.host == host)
						seen = &r;
				if (seen != nullptr && seen->version == version)
					return;
				const std::string now = RaiseReasonLocked(host);
				const bool nowWantsGpu = RaisingWantsGpuLocked(host);
				if (seen == nullptr)
				{
					RaiseSeen r;
					r.host = host;
					raiseSeen_.push_back(r);
					seen = &raiseSeen_.back();
				}
				if (now == seen->applied && nowWantsGpu == seen->appliedWantsGpu)
				{
					seen->version = version;   // nothing to change for this host: the configured state (or the raise in force) stays
					return;
				}
				flag = seen->originalFlag;
			}
			Reconcile(host, flag);
		}

		bool SkeletonModule::CachedSettings(const void* host, Settings& out, std::string& problem) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const RaiseSeen& r : raiseSeen_)
				if (r.host == host && r.haveSettings)
				{
					out = r.settings;
					problem = r.settingsProblem;
					return true;
				}
			return false;
		}

		void SkeletonModule::StoreSettings(const void* host, const Settings& settings, const std::string& problem)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			RaiseSeen* seen = nullptr;
			for (RaiseSeen& r : raiseSeen_)
				if (r.host == host)
					seen = &r;
			if (!seen)
			{
				raiseSeen_.emplace_back();
				seen = &raiseSeen_.back();
				seen->host = host;
			}
			seen->haveSettings = true;
			seen->settings = settings;
			seen->settingsProblem = problem;
		}

		void SkeletonModule::ClearCachedSettings(const void* host)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (RaiseSeen& r : raiseSeen_)
				if (r.host == host)
				{
					r.haveSettings = false;
					r.settings = Settings();
					r.settingsProblem.clear();
				}
		}

		void SkeletonModule::EraseRaiseSeen(const void* host)
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (auto it = raiseSeen_.begin(); it != raiseSeen_.end(); ++it)
				if (it->host == host)
				{
					raiseSeen_.erase(it);
					break;
				}
		}

		size_t SkeletonModule::EraseExternal(const void* host)
		{
			size_t erased = 0;
			bool aheadMoved = false;
			{
				std::lock_guard<std::mutex> lock(externalMutex_);
				bool raising = false;
				for (size_t i = 0; i < external_.size();)
				{
					if (external_[i].host == host)
					{
						raising = raising || RaisingLocked(external_[i]);
						const bool hadAhead = external_[i].aheadNeed > 0u;
						external_.erase(external_.begin() + static_cast<std::ptrdiff_t>(i));
						if (hadAhead)
						{
							externalAheadCount_.fetch_sub(1u, std::memory_order_release);
							aheadMoved = true;
						}
						++erased;
					}
					else
						++i;
				}
				if (erased != 0)
				{
					externalVersion_.fetch_add(1, std::memory_order_release);
					// GF-P2b S3 / P-04: the declaring components learn that their entry went (ExternalErasures), the tap generation untouched.
					// Bounded 64-entry LRU (never erased on GpuReleased; evicts oldest entry only when full).
					bool counted = false;
					for (size_t i = 0; i < externalErasures_.size(); ++i)
						if (externalErasures_[i].first == host)
						{
							std::pair<const void*, uint64_t> item = externalErasures_[i];
							++item.second;
							externalErasures_.erase(externalErasures_.begin() + static_cast<std::ptrdiff_t>(i));
							externalErasures_.push_back(item);
							counted = true;
							break;
						}
					if (!counted)
					{
						if (externalErasures_.size() >= kMaxExternalErasures)
							externalErasures_.erase(externalErasures_.begin());
						externalErasures_.push_back(std::make_pair(host, uint64_t(1)));
					}
				}
				if (raising)
					raiseVersion_.fetch_add(1, std::memory_order_release);
			}
			if (erased != 0 && host != nullptr)
			{
				const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
				const uint32_t rtid = aheadMoved ? RenderTidOf(host) : 0u;
				if (aheadMoved && mh && mh->memo && mh->memo->Seals() > 0 && rtid != 0u
					&& static_cast<uint32_t>(GetCurrentThreadId()) == rtid)
				{
					DeriveMemoWindow(host, mh, mh->memo->Window().current, LaneStateOf(host), false);
				}
				else
				{
					const bool isOrig = Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host);
					SyncChromaAheadDemand(host, mh ? mh->memo.get() : nullptr, isOrig);
				}
			}
			return erased;
		}

		uint64_t SkeletonModule::ExternalErasures(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			for (const std::pair<const void*, uint64_t>& e : externalErasures_)
				if (e.first == host)
					return e.second;
			return 0;
		}

		DitherNeedGpuInputs SkeletonModule::ReadDitherNeedGpuInputs(const void* host, uint64_t seq) const
		{
			DitherNeedGpuInputs out;
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || !st->active.load(std::memory_order_acquire) || seq == 0)
				return out;
			const std::shared_ptr<Bundle> b = std::atomic_load(&st->bundle);
			if (!b || !b->wiring.dispatcher || !st->dispatcher || b->wiring.dispatcher != st->dispatcher.get())
				return out;
			const SkeletonGpuDispatcher* disp = b->wiring.dispatcher;
			const int w = static_cast<int>(b->dims.width);
			const int h = static_cast<int>(b->dims.height);
			if (w <= 0 || h <= 0)
				return out;
			const int B = RegionEvidence::BlockSizeFor(h);
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(w, h, B);
			// B3 / A2: lane P10 uses LumaSplitScaleForHeight(h) >= 1.0 (B=16 at <=720p while P11 stays B=8).
			const int p10B = GrainSplit::Gpu::BlockFor(GrainSplit::Gpu::LumaSplitScaleForHeight(h));
			out.srcW = w;
			out.srcH = h;
			out.gridW = g.gw;
			out.gridH = g.gh;
			out.blockPx = B;
			out.grainBlockPx = p10B;

			const std::shared_ptr<VpSkeleton::LaneState> ls = b->lane.State();
			auto ringParityOk = [&ls](VpSkeleton::ProductId pid, const VpLaneProducts::GpuProductTextures* set) -> bool {
				if (!ls || !ls->graph.valid || !set)
					return false;
				const int ni = ls->IndexOf(pid);
				return ni >= 0 && set->RingBuffers() == size_t(ls->graph.nodes[size_t(ni)].ring);
			};

			const AnalysisLane::ProductRead r10 = b->lane.ReadOf(VpSkeleton::kP10GrainSplit, seq);
			if (r10.state == AnalysisLane::ProductRead::Ring || r10.state == AnalysisLane::ProductRead::Live)
			{
				if (const VpLaneProducts::GpuProductTextures* set10 = disp->TexturesOf(VpSkeleton::kP10GrainSplit))
				{
					// Compact layout: [splitA, splitB, blocks] (term 2); Full layout: [split, blocks] (term 1).
					const size_t blocksTerm = b->wiring.compactGrain ? 2u : 1u;
					const bool ringOk = r10.state != AnalysisLane::ProductRead::Ring
						|| ringParityOk(VpSkeleton::kP10GrainSplit, set10);
					if (ringOk && r10.info.index >= 0 && blocksTerm < set10->TermCount())
					{
						const pl_tex tex = r10.state == AnalysisLane::ProductRead::Ring
							? set10->Ring(static_cast<size_t>(r10.info.index), blocksTerm)
							: set10->Live(static_cast<size_t>(r10.info.index), blocksTerm);
						if (tex != nullptr)
						{
							out.gsBlocks = tex;
							out.grainSeq = seq;
							out.haveGrain = true;
						}
					}
				}
			}

			const VpSkeleton::ProductId p11Id = RegionProductId();
			const AnalysisLane::ProductRead r11 = b->lane.ReadOf(p11Id, seq);
			if (r11.state == AnalysisLane::ProductRead::Ring || r11.state == AnalysisLane::ProductRead::Live)
			{
				if (const VpLaneProducts::GpuProductTextures* set11 = disp->TexturesOf(p11Id))
				{
					const bool ringOk = r11.state != AnalysisLane::ProductRead::Ring
						|| ringParityOk(p11Id, set11);
					if (ringOk && r11.info.index >= 0 && set11->TermCount() >= DitherNeedGpuInputs::kPrecursors)
					{
						bool allOk = true;
						for (size_t t = 0; t < DitherNeedGpuInputs::kPrecursors; ++t)
						{
							const pl_tex tex = r11.state == AnalysisLane::ProductRead::Ring
								? set11->Ring(static_cast<size_t>(r11.info.index), t)
								: set11->Live(static_cast<size_t>(r11.info.index), t);
							out.precursors[t] = tex;
							if (tex == nullptr)
								allOk = false;
						}
						if (allOk)
						{
							out.evidenceSeq = seq;
							out.haveEvidence = true;
						}
					}
				}
			}
			return out;
		}

		void SkeletonModule::SyncDitherNeedDisplayFacts(const void* host, const DitherNeedDisplayFacts& facts)
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || !st->dispatcher)
				return;
			// Change-only so LightLevelKernel's LUT generation only bumps when display facts actually change (POD1-M7: zero per-frame heap alloc;
			// CB-C-4: a field-by-field comparison, not a size-limited formatted key).
			if (st->haveDisplayFacts && SameDisplayFactsKey(st->lastDisplayFacts, facts))
				return;
			st->lastDisplayFacts = facts;
			st->haveDisplayFacts = true;

			if (VpLaneProducts::IProductKernel* k11 = st->dispatcher->KernelOf(VpSkeleton::kP11RegionBlockStats))
			{
				auto* region = static_cast<VpLaneProducts::RegionStatsKernel*>(k11);
				RegionEvidence::VisibilityParams vis;
				vis.displayPeakNits = facts.displayPeakNits;
				vis.weber = facts.weber;
				const double darkFloor = facts.displayBlackNits + facts.ambientNits;
				if (darkFloor > 0.0)
					vis.darkNits = darkFloor;
				region->SetDisplayFacts(facts.regionTransfer, facts.sdrWhiteNits, vis);
			}
			if (VpLaneProducts::IProductKernel* k12 = st->dispatcher->KernelOf(VpSkeleton::kP12LightLevel))
			{
				auto* light = static_cast<VpLaneProducts::LightLevelKernel*>(k12);
				LightLevel::Settings ls;
				ls.weber = facts.weber;
				ls.ambientNits = facts.ambientNits;
				ls.sdrTargetNits = facts.llSdrTargetNits;
				ls.sdrBlackNits = facts.llSdrBlackNits;
				ls.displayWhiteNits = facts.sdrWhiteNits;
				ls.displayBlackNits = facts.displayBlackNits;
				ls.transfer = facts.llTransfer == 1 ? LightLevel::Transfer::Srgb
					: facts.llTransfer == 2 ? LightLevel::Transfer::Power : LightLevel::Transfer::Bt1886;
				ls.gammaPower = facts.llGammaPower;
				ls.toneMapping = facts.llToneMapping;
				ls.quality = facts.llQuality;
				ls.shape.knee = facts.llSdrToneKnee;
				ls.shape.headroom = facts.llSdrToneHeadroom;
				ls.shape.kneeStart = facts.llSdrToneKneeStart;
				ls.shape.kneeStrength = facts.llSdrToneKneeStrength;

				LightLevel::Context lc;
				lc.kind = facts.llContextKind == 1 ? LightLevel::Context::HdrPassthrough
					: facts.llContextKind == 2 ? LightLevel::Context::HdrToSdr : LightLevel::Context::Sdr;
				lc.fullRange = facts.llFullRange;
				lc.sourcePeakNits = facts.llSourcePeakNits;
				lc.sourceMinNits = facts.llSourceMinNits;
				lc.displayPeakNits = facts.displayPeakNits;
				lc.dynamicPeakNits = facts.llDynamicPeakNits;
				light->SetSettings(ls, lc);
			}
		}

		VpLaneProducts::LightLevelKernel* SkeletonModule::LightLevelKernelOf(const void* host)
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || !st->dispatcher)
				return nullptr;
			return static_cast<VpLaneProducts::LightLevelKernel*>(st->dispatcher->KernelOf(VpSkeleton::kP12LightLevel));
		}

		void SkeletonModule::SetSealObserver(const void* host, SealObserver observer)
		{
			if (!host)
				return;
			if (!observer)
			{
				if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
					std::atomic_store(&rec->sealObserver, std::shared_ptr<const SealObserver>());
				return;
			}
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				std::atomic_store(&rec->sealObserver, std::make_shared<const SealObserver>(std::move(observer)));
		}

		void SkeletonModule::SetExternalLiveFill(const void* host, ExternalLiveFill fill)
		{
			if (!host)
				return;
			if (!fill)
			{
				if (const std::shared_ptr<HostRecord> rec = records_.Find(host))
					std::atomic_store(&rec->externalLiveFill, std::shared_ptr<const ExternalLiveFill>());
				return;
			}
			if (const std::shared_ptr<HostRecord> rec = RecordOf(host, true))
				std::atomic_store(&rec->externalLiveFill, std::make_shared<const ExternalLiveFill>(std::move(fill)));
		}

		size_t SkeletonModule::ExternalEntriesOf(const void* host) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			size_t n = 0;
			for (const ExternalEntry& e : external_)
				n += e.host == host ? 1u : 0u;
			return n;
		}

		void SkeletonModule::ClearExternalDemand(const void* host, const void* owner)
		{
			bool cleared = false;
			bool aheadMoved = false;
			{
				std::lock_guard<std::mutex> lock(externalMutex_);
				for (size_t i = 0; i < external_.size(); ++i)
					if (external_[i].host == host && external_[i].owner == owner)
					{
						const bool raising = RaisingLocked(external_[i]);
						const bool hadAhead = external_[i].aheadNeed > 0u;
						external_.erase(external_.begin() + static_cast<std::ptrdiff_t>(i));
						if (hadAhead)
						{
							externalAheadCount_.fetch_sub(1u, std::memory_order_release);
							aheadMoved = true;
						}
						externalVersion_.fetch_add(1, std::memory_order_release);
						if (raising)
							raiseVersion_.fetch_add(1, std::memory_order_release);   // withdrawn: the host's next Begin lowers the lane / store again
						cleared = true;
						break;
					}
			}
			if (cleared && host != nullptr)
			{
				const std::shared_ptr<MemoHost> mh = MemoEntryOf(host);
				const uint32_t rtid = aheadMoved ? RenderTidOf(host) : 0u;
				if (aheadMoved && mh && mh->memo && mh->memo->Seals() > 0 && rtid != 0u
					&& static_cast<uint32_t>(GetCurrentThreadId()) == rtid)
				{
					DeriveMemoWindow(host, mh, mh->memo->Window().current, LaneStateOf(host), false);
				}
				else
				{
					const bool isOrig = Vpv::Hub::ExtensionHub::Instance().OriginalPathway(host);
					SyncChromaAheadDemand(host, mh ? mh->memo.get() : nullptr, isOrig);
				}
			}
		}

		// Adds this host's external consumers (ids not already in `consumers`: the first wins, the rest are counted) and products.
		bool SkeletonModule::CollectExternal(const void* host, std::vector<VpSkeleton::ConsumerDecl>& consumers,
			std::vector<VpSkeleton::ProductId>& products, bool& wantsCameraFit, size_t& duplicates) const
		{
			std::lock_guard<std::mutex> lock(externalMutex_);
			bool any = false;
			for (const ExternalEntry& e : external_)
			{
				if (e.host != host)
					continue;
				any = true;
				for (const VpSkeleton::ConsumerDecl& c : e.consumers)
				{
					bool taken = false;
					for (const VpSkeleton::ConsumerDecl& have : consumers)
						taken = taken || have.id == c.id;
					if (taken)
					{
						++duplicates;
						continue;
					}
					consumers.push_back(c);
					// Owner 2026-12-09 (TD Pre-Compute Contract, superseding OD:1189): active TD is a standalone
					// motion/camera starter (off & Original withdraw TD's demand completely).
					wantsCameraFit = wantsCameraFit || ReadsCameraProduct(c);
				}
				for (VpSkeleton::ProductId p : e.products)
				{
					bool have = false;
					for (VpSkeleton::ProductId q : products)
						have = have || q == p;
					if (!have)
						products.push_back(p);
				}
			}
			return any;
		}

		FeedCounters SkeletonModule::FeedCountersOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			return st ? st->feed : FeedCounters();
		}

		P2LaneFeed::Counters SkeletonModule::P2FeedCountersOf(const void* host) const
		{
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			const std::shared_ptr<P2LaneFeed> feed = st ? std::atomic_load(&st->p2Feed) : nullptr;
			return feed ? feed->Read() : P2LaneFeed::Counters();
		}

		bool SkeletonModule::EngineFieldFactsOf(const void* host, uint64_t seq, EngineFieldFacts& out) const
		{
			out = EngineFieldFacts();
			const std::shared_ptr<HostState> st = LaneStateOf(host);
			if (!st || seq == 0)
				return false;
			const EngineFieldFacts& f = st->facts[static_cast<size_t>(seq % kFactsRing)];
			if (f.seq != seq)
				return false;
			out = f;
			return true;
		}

		void SkeletonModule::RetryEngineFeedForTesting(const void* host)
		{
			if (const std::shared_ptr<HostState> st = LaneStateOf(host))
				FeedEngine(*st, true);
		}

		// =========================================================================
	}
}
