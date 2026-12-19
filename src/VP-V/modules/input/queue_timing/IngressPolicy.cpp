// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>
#include "IngressPolicy.h"
#include "IngressPulldownStep.h"
#include "IngressState.h"
#include <VP-V/core/lib/GeneralRateLog.h>

#include <VP-V/core/RunningPathway.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/hub/HostSlots.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <VP-V/core/lib/ShortcutDefaults.h>

#include <atomic>
#include <memory>
#include <string>

namespace Vpv
{
	namespace Ingress
	{
		namespace
		{
			// Single-word pathway state: bit 0 = active Original pathway flag, upper 63 bits = monotonic update
			// sequence so a BindImplHost sync can never overwrite a concurrent SettingsApplied / NoteOriginalPathway.
			constexpr uint64_t kOriginalBit = 1u;
			constexpr uint64_t kSeqStep = 2u;

			struct Entry
			{
				const void* host = nullptr;
				DecideFn decide = nullptr;
				QueueTargetFn queueTarget = nullptr;
				FaultFn fault = nullptr;
				void* self = nullptr;
				std::atomic<uint64_t> faults{ 0 };   // this renderer's contained throws (slice 4 F4: per renderer)
				std::atomic<const void*> implHost{ nullptr };   // S1-M1: associated Impl* for SettingsApplied / GpuReleased
				std::atomic<uint64_t> pathwayState{ 0 };        // PHASE 1 + S1-M1: (seq << 1) | originalBit
			};

			void StorePathway(Entry& entry, bool original)
			{
				uint64_t cur = entry.pathwayState.load(std::memory_order_acquire);
				for (;;)
				{
					const uint64_t next = ((cur & ~kOriginalBit) + kSeqStep) | (original ? kOriginalBit : 0u);
					if (entry.pathwayState.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_acquire))
						return;
				}
			}

			Hub::HostSlots<Entry>& Slots()
			{
				static Hub::HostSlots<Entry> slots;
				return slots;
			}
			std::atomic<size_t>& Unbound()
			{
				static std::atomic<size_t> count{ 0 };
				return count;
			}
		}

		HostBinding::HostBinding(const void* host, DecideFn decide, void* self, QueueTargetFn queueTarget, FaultFn fault)
			: host_(host)
		{
			if (!host || !decide)
				return;
			std::shared_ptr<Entry> entry = std::make_shared<Entry>();
			entry->host = host;
			entry->decide = decide;
			entry->self = self;
			entry->queueTarget = queueTarget;
			entry->fault = fault;
			entry->pathwayState.store(Vpv::RunningPathway::Original() ? kOriginalBit : 0u, std::memory_order_release);
			registered_ = Slots().Put(host, entry);
			if (registered_)
				return;
			unbound_ = true;
			Unbound().fetch_add(1, std::memory_order_relaxed);
			DebugLog::Log("Ingress policy: renderer %p not registered (slot table full or key in use); pulldown detection, "
				"the film clock and the stale-delivery gap are off for it", host);
		}

		HostBinding::~HostBinding()
		{
			if (registered_)
				Slots().Remove(host_, true);
			if (unbound_)
				Unbound().fetch_sub(1, std::memory_order_relaxed);
		}

		bool Decide(RE::IngressContext& ic)
		{
			const std::shared_ptr<Entry> entry = Slots().Find(ic.host);
			if (!entry || !entry->decide)
				return false;
			const int64_t arrivalBefore = ic.arrivalQpc;
			// Slice 4 F2: the host's own gap facts, restored if the decision throws half-way.
			const bool gapBefore = ic.gapBefore, discontinuity = ic.discontinuity;
			const uint32_t gapFrames = ic.gapFrames;
			const char* const gapCause = ic.gapCause;
			try
			{
				return entry->decide(entry->self, ic);
			}
			catch (...)
			{
			}
			// Audit slice 3 F1: visible, never silent. The frame is queued (no drop), as a no-fill gap without film
			// timing at its pre-decision arrival; the detector starts over on the next frame.
			const uint64_t faults = entry->faults.fetch_add(1, std::memory_order_relaxed) + 1;
			if ((faults & (faults - 1)) == 0)
				DebugLog::Log("Ingress policy: the pulldown / film clock decision threw (%llu so far); the frame is queued as a gap "
					"and the detector restarts", static_cast<unsigned long long>(faults));
			ic.drop = false;
			ic.gapBefore = gapBefore;
			ic.gapFrames = gapFrames;
			ic.gapCause = gapCause;
			ic.discontinuity = discontinuity;
			if (!ic.gapBefore)
			{
				ic.gapBefore = true;   // never a pair across the fault
				ic.gapFrames = 0;
				ic.gapCause = "ingress policy fault";
			}
			ic.arrivalQpc = arrivalBefore;
			ic.filmHz = 0.0;
			ic.filmUpdate = false;
			if (entry->fault)
			{
				try { entry->fault(entry->self); }
				catch (...)
				{
					try { DebugLog::Log("Ingress policy fault-reset callback threw"); } catch (...) {}
				}
			}
			return true;
		}

		void QueueTarget(const void* host, RE::QueueTargetContext& qc)
		{
			const std::shared_ptr<Entry> entry = Slots().Find(host);
			if (entry && entry->queueTarget)
				entry->queueTarget(entry->self, qc);
		}

		void BindImplHost(const void* rendererHost, const void* implHost)
		{
			if (!rendererHost)
				return;
			const std::shared_ptr<Entry> entry = Slots().Find(rendererHost);
			if (!entry)
				return;
			uint64_t expected = entry->pathwayState.load(std::memory_order_acquire);
			if (entry->implHost.exchange(implHost, std::memory_order_acq_rel) == implHost)
				return;
			if (!implHost)
				return;
			for (;;)
			{
				std::atomic_thread_fence(std::memory_order_seq_cst);
				uint32_t fixBits = 0;
				bool synced = false;
				bool original = false;
				if (Hub::ExtensionHub::Instance().FixSwitchBits(implHost, fixBits))
				{
					synced = true;
					original = IngressState::FixSwitchesFromBits(fixBits).originalPathway;
				}
				else if (Hub::ExtensionHub::Instance().OriginalPathway(implHost))
				{
					synced = true;
					original = true;
				}
				if (!synced)
					return;
				if (((expected & kOriginalBit) != 0u) == original)
				{
					const uint64_t latest = entry->pathwayState.load(std::memory_order_acquire);
					if (latest == expected)
						return;
					expected = latest;
					continue;
				}
				const uint64_t next = ((expected & ~kOriginalBit) + kSeqStep) | (original ? kOriginalBit : 0u);
				if (entry->pathwayState.compare_exchange_weak(expected, next, std::memory_order_acq_rel, std::memory_order_acquire))
					return;
			}
		}

		void NoteOriginalPathway(const void* host, bool original)
		{
			if (const std::shared_ptr<Entry> entry = Slots().Find(host))
				StorePathway(*entry, original);
		}

		void SyncRunningPathway(const void* rendererHost, bool original)
		{
			Vpv::RunningPathway::Store(original);
			if (rendererHost)
				NoteOriginalPathway(rendererHost, original);
		}

		void SyncRunningPathwayFromConfig(const void* rendererHost, const ConfigFile* config)
		{
			if (!config)
				return;
			const bool original = OriginalPathwayForConfig(
				[config](const char* section, const char* key, std::string& out) { return config->TryGetString(section, key, out); });
			SyncRunningPathway(rendererHost, original);
		}

		bool OriginalPathwayOf(const void* host)
		{
			const std::shared_ptr<Entry> entry = Slots().Find(host);
			return entry && (entry->pathwayState.load(std::memory_order_acquire) & kOriginalBit) != 0;
		}

		bool IngressState::SyncIngressSwitches(const FixSwitches& f, std::atomic<bool>& queueTimingFixes, std::atomic<bool>& motionHistoryFixes)
		{
			m_pulldownFixes.store(f.pulldownFixes, std::memory_order_relaxed);
			m_timingContinuityFixes.store(f.timingContinuityFixes, std::memory_order_relaxed);
			m_cadenceClassFixes.store(f.cadenceClassFixes, std::memory_order_relaxed);
			m_pulldownDetection.store(f.pulldownDetection && !f.originalPathway, std::memory_order_relaxed);
			queueTimingFixes.store(f.queueTimingFixes, std::memory_order_relaxed);
			motionHistoryFixes.store(f.motionHistoryFixes, std::memory_order_relaxed);
			const bool prevOriginal = m_originalPathway.exchange(f.originalPathway, std::memory_order_acq_rel);
			if (f.originalPathway || !f.pulldownDetection)
				GeneralRate::NoteFallback(m_pulldownRateFallback, true, "pulldown contradiction window", 0.0);
			if (f.originalPathway)
			{
				ClearPulldownWhenOff();
				m_captureStaleGapPending = false;
				m_captureStaleGapCause = nullptr;
				m_pulldownFrameFacts = CadenceFacts{};
			}
			else if (prevOriginal)
			{
				m_pulldownResetRequested.store(true, std::memory_order_release);
				m_pulldownForceGap = true;
			}
			return prevOriginal != f.originalPathway;
		}

		IngressState::~IngressState()
		{
			GeneralRate::NoteFallback(m_pulldownRateFallback, true, "pulldown contradiction window", 0.0);
		}

		void IngressState::ResetPulldown()
		{
			GeneralRate::NoteFallback(m_pulldownRateFallback, true, "pulldown contradiction window", 0.0);
			m_pulldown.Reset();
			m_pulldownClock.Reset();
			m_pulldownSignature = 0;
			m_captureSignature.Reset();
			m_pulldownFilmQpc = 0;
			m_pulldownFilmIsFrameStart = false;
			m_pulldownCadenceLatenessMaxMs.store(0.0, std::memory_order_relaxed);
			m_pulldownAcquiring.store(false, std::memory_order_relaxed);
			m_pulldownLiveResetRequested.store(false, std::memory_order_release);
		}

		void IngressState::RequestPulldownResetAfterFault()
		{
			m_pulldownResetRequested.store(true, std::memory_order_release);
			m_pulldownAcquiring.store(false, std::memory_order_relaxed);
		}

		bool IngressState::ClearPulldownWhenOff()
		{
			const bool wasAcquiring = m_pulldownAcquiring.exchange(false, std::memory_order_relaxed);
			const bool wasLocked = m_pulldownCadence.load(std::memory_order_relaxed) != 0 || m_pulldown.Locked();
			if (wasLocked || wasAcquiring)
			{
				ResetPulldown();
				m_pulldownCadence.store(0, std::memory_order_relaxed);
			}
			return wasLocked;
		}

		void SyncHostFromImpl(const void* rendererHost, const void* implHost, IngressState& state,
			std::atomic<bool>& queueTimingFixes, std::atomic<bool>& motionHistoryFixes)
		{
			if (!rendererHost || !implHost)
				return;
			BindImplHost(rendererHost, implHost);
			const std::shared_ptr<Entry> entry = Slots().Find(rendererHost);
			if (!entry)
			{
				uint32_t fixBits = 0;
				if (Hub::ExtensionHub::Instance().FixSwitchBits(implHost, fixBits))
				{
					const IngressState::FixSwitches switches = IngressState::FixSwitchesFromBits(fixBits);
					state.SyncIngressSwitches(switches, queueTimingFixes, motionHistoryFixes);
				}
				return;
			}
			uint64_t expected = entry->pathwayState.load(std::memory_order_acquire);
			for (;;)
			{
				std::atomic_thread_fence(std::memory_order_seq_cst);
				uint32_t fixBits = 0;
				if (!Hub::ExtensionHub::Instance().FixSwitchBits(implHost, fixBits))
					return;
				const IngressState::FixSwitches switches = IngressState::FixSwitchesFromBits(fixBits);
				if (((expected & kOriginalBit) != 0u) == switches.originalPathway)
				{
					const uint64_t latest = entry->pathwayState.load(std::memory_order_acquire);
					if (latest == expected)
					{
						state.SyncIngressSwitches(switches, queueTimingFixes, motionHistoryFixes);
						return;
					}
					expected = latest;
					continue;
				}
				const uint64_t next = ((expected & ~kOriginalBit) + kSeqStep) | (switches.originalPathway ? kOriginalBit : 0u);
				if (entry->pathwayState.compare_exchange_weak(expected, next, std::memory_order_acq_rel, std::memory_order_acquire))
				{
					state.SyncIngressSwitches(switches, queueTimingFixes, motionHistoryFixes);
					return;
				}
			}
		}

		size_t BoundHosts() { return Slots().States(); }
		size_t UnboundRenderers() { return Unbound().load(std::memory_order_relaxed); }
		uint64_t IngressFaults()
		{
			uint64_t total = 0;   // over the live renderers only: a retired renderer's faults go with it
			Slots().ForEach([&](const void*, const std::shared_ptr<Entry>& e) { total += e->faults.load(std::memory_order_relaxed); });
			return total;
		}

		void IngressPolicy::OnLifecycle(RE::LifecycleFacts& f)
		{
			if (!f.host)
				return;
			if (f.kind == RE::Lifecycle::SettingsApplied)
			{
				std::atomic_thread_fence(std::memory_order_seq_cst);
				const bool original = f.code != 0;
				Slots().ForEach([&](const void*, const std::shared_ptr<Entry>& entry)
				{
					if (entry->implHost.load(std::memory_order_acquire) == f.host)
						StorePathway(*entry, original);
				});
			}
			else if (f.kind == RE::Lifecycle::GpuReleased || f.kind == RE::Lifecycle::Shutdown)
			{
				Slots().ForEach([&](const void*, const std::shared_ptr<Entry>& entry)
				{
					const void* expected = f.host;
					entry->implHost.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);
				});
			}
		}

		// Original pathway: not handled, so Bill's pre-filled facts stand (his OnVideoFrame: no pulldown, no stale gap).
		bool IngressPolicy::OnDecideIngress(RE::FrameContext&, RE::IngressContext& ic)   // VPV-GATED
		{
			const bool originalPathway = OriginalPathwayOf(ic.host);
			if (originalPathway) return false;
			return Decide(ic);
		}

		// Original pathway: qc.target stays Bill's own value (PrefillTargetLocked's ClampDesiredDepthToCapacity, which
		// BillQueuePolicy::QueueTarget computed from the same inputs before).
		void IngressPolicy::OnQueueTarget(RE::FrameContext& c, RE::QueueTargetContext& qc)   // VPV-GATED
		{
			const bool originalPathway = OriginalPathwayOf(c.host);
			if (originalPathway) return;
			QueueTarget(c.host, qc);
		}

		void IngressPolicy::OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& lines, const char*, const char*)
		{
			if (kind != RE::StatusKind::Fallbacks)
				return;
			if (ctx.host != nullptr &&
				(Hub::ExtensionHub::Instance().OriginalPathway(ctx.host) || OriginalPathwayOf(ctx.host)))
				return;
			// One id per line (FallbackStatus::Ids splits a heading on top-level "; ").
			if (UnboundRenderers() > 0)
				lines.push_back("ingress policy (renderer not registered: pulldown, film clock, stale gap off)");
			if (const uint64_t faults = IngressFaults())
				lines.push_back("ingress_fault (" + std::to_string(faults) + " pulldown/film clock exception(s); detector restarted)");
		}

		bool StepSignatureAndPulldown(uint64_t sig, CaptureSignature& cap, uint64_t& pdSig, bool pdOn, CadenceFacts& f)
		{
			f.captureValid = f.valid = true;
			f.captureRepeat = cap.Step(sig);
			if (!pdOn)
				return false;
			const bool rep = sig != 0 && sig == pdSig;
			pdSig = sig;
			return rep;
		}

		void ApplyPulldownSettingsIfChanged(IngressState& state, bool fixes, bool classFixes)
		{
			if (fixes == state.m_pulldownFixesApplied && classFixes == state.m_cadenceClassFixesApplied)
				return;
			const bool clockForm = fixes != state.m_pulldownFixesApplied;
			state.m_pulldownFixesApplied = fixes;
			state.m_cadenceClassFixesApplied = classFixes;
			Pulldown::Settings settings;
			settings.keepLockAcrossMisses = settings.rephaseInPlace = settings.cadenceAwareClock = fixes;
			// Hunt 2 (cadence_class_fixes): the exclusive film floor (H1), lateness while the
			// phase is uncertain (M1) and a retry that needs the locked phase to fail (L3).
			settings.exclusiveFilmFloor = settings.trackingLatenessMax = settings.retryNeedsFailure = classFixes;
			// Real-footage suite 2026-10-18: a lock needs a maximally even pattern (no mixed-cadence lock).
			settings.maximallyEvenPattern = classFixes;
			state.m_pulldown.SetSettings(settings);
			// Bug hunt 2026-10-17: the clock's form changes with the switch (cadence-aware
			// or not): start it over, and no pair across the change.
			if (clockForm)
			{
				// Hunt 2 (L1): a clock in use restarting is a break whatever pulldown_fixes now says.
				state.m_pulldownForceGap = state.m_pulldownForceGap || state.m_pulldownClock.InUse();
				state.m_pulldownClock.Reset();
				state.m_pulldown.MarkDiscontinuity();
			}
		}

		void RegisterIngressPolicy()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Vpv::RunningPathway::SetHostPathwaySink(&NoteOriginalPathway);
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new IngressPolicy()));
		}
	}
}
