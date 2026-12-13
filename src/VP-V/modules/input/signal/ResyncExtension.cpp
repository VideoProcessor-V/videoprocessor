// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>
#include "ResyncExtension.h"

#include <DebugLog.h>
#include <VideoState.h>
#include <vprenderer/AlphaQueuePolicy.h>

#include <VP-V/core/FramesInFlight.h>
#include <VP-V/modules/input/signal/ResyncCallSites.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

namespace Vpv
{
	namespace Resync
	{
		namespace RE = RendererExtension;

		namespace
		{
			double SteadySeconds()
			{
				return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
			}

			// Fixed host table protected by a short slot lock (D-M1 / S2 PROD-M2): readers snapshot a
			// std::shared_ptr<HostResync> so off-render-thread callbacks pin HostResync lifetime safely
			// across concurrent HostBinding::~HostBinding() teardown without raw-pointer UAF.
			constexpr size_t kHostSlots = 16;
			struct Slot
			{
				const void* key = nullptr;
				std::weak_ptr<HostResync> state;   // IN-A-10: the table never owns; HostBinding is the sole owner
			};
			std::mutex& SlotMutex()
			{
				static std::mutex m;
				return m;
			}
			std::array<Slot, kHostSlots>& Slots()
			{
				static std::array<Slot, kHostSlots> slots;
				return slots;
			}
			// IN-A-10 / M1: one reader SECTION. While it lives the HostResync's `inSection` is raised, and the strong
			// reference exists only inside it; HostBinding::~HostBinding waits for inSection == 0 before the host's
			// Shadow / Drive can go. The count is raised under SlotMutex, the same lock the unregister takes, so a
			// section either began before the unregister (and is waited for) or finds no state at all.
			// Sections open on THIS thread, per HostResync (M1: a teardown on a thread inside its own section must not wait for it).
			std::vector<const HostResync*>& ThreadSections()
			{
				thread_local std::vector<const HostResync*> open;
				return open;
			}
			size_t ThreadSectionsOn(const HostResync* state)
			{
				const std::vector<const HostResync*>& open = ThreadSections();
				return static_cast<size_t>(std::count(open.begin(), open.end(), state));
			}
			class Section
			{
			public:
				Section() = default;
				explicit Section(std::shared_ptr<HostResync> strong) : p_(std::move(strong))
				{
					if (p_)
					{
						// Push BEFORE incrementing inSection so a std::bad_alloc cannot leak inSection and hang ~HostBinding().
						ThreadSections().push_back(p_.get());
						p_->inSection.fetch_add(1, std::memory_order_acq_rel);
					}
				}
				Section(Section&& o) noexcept : p_(std::move(o.p_)) {}   // the thread's record keeps the same HostResync
				Section(const Section&) = delete;
				Section& operator=(const Section&) = delete;
				Section& operator=(Section&&) = delete;
				~Section()
				{
					// The strong reference goes first: teardown, released by the decrement, must not see this section's own
					// reference as a stored copy (a false leak). It keeps the object alive until the decrement is done.
					HostResync* const state = p_.get();
					if (!state)
						return;
					std::vector<const HostResync*>& open = ThreadSections();
					const auto it = std::find(open.rbegin(), open.rend(), state);
					if (it != open.rend())
						open.erase(std::next(it).base());
					p_.reset();
					state->inSection.fetch_sub(1, std::memory_order_acq_rel);
				}
				explicit operator bool() const { return p_ != nullptr; }
				HostResync* operator->() const { return p_.get(); }
				HostResync& operator*() const { return *p_; }
				HostResync* get() const { return p_.get(); }
				// A stored copy (outside any section): LookupFor's contract. Its use after teardown is made safe by
				// HostResync::hostAlive, not by the section.
				std::shared_ptr<HostResync> Stored() const { return p_; }

			private:
				std::shared_ptr<HostResync> p_;
			};
			Section SnapshotFor(const void* host)
			{
				if (!host)
					return Section();
				std::lock_guard<std::mutex> lock(SlotMutex());
				for (const Slot& s : Slots())
				{
					if (s.key != host)
						continue;
					// lock() per use: the strong reference lives only as long as the caller's section.
					std::shared_ptr<HostResync> strong = s.state.lock();
					if (strong && strong->host == host && strong->hostAlive.load(std::memory_order_acquire))
						return Section(std::move(strong));
				}
				return Section();
			}
			std::atomic<unsigned long long>& Overflows()
			{
				static std::atomic<unsigned long long> n{ 0 };
				return n;
			}
			// IN-A-10: a HostResync whose teardown wait expired is moved here and never destroyed (a counted, visible
			// leak), so a reader that still holds a strong copy never sees its object freed under it.
			std::vector<std::shared_ptr<HostResync>>& LeakedStates()
			{
				static std::vector<std::shared_ptr<HostResync>>* leaked = new std::vector<std::shared_ptr<HostResync>>();
				return *leaked;
			}
			std::mutex& LeakedStatesMutex()
			{
				static std::mutex m;
				return m;
			}
			std::atomic<uint64_t>& TeardownInSection()
			{
				static std::atomic<uint64_t> n{ 0 };
				return n;
			}
			std::atomic<uint64_t>& SlowTeardownCount()
			{
				static std::atomic<uint64_t> n{ 0 };
				return n;
			}
			std::atomic<uint64_t>& LeakedSnapshots()
			{
				static std::atomic<uint64_t> n{ 0 };
				return n;
			}
			std::atomic<unsigned long long>& Faults()
			{
				static std::atomic<unsigned long long> n{ 0 };
				return n;
			}

			// Render-thread status text, refreshed on an era change and every kStatusEvery seals.
			constexpr uint64_t kStatusEvery = 32;
			void RefreshDriveStatus(HostResync& h)
			{
				std::string text = h.seal.Describe() + "; " + h.metrics.StatusText() + "; " + h.dv.StatusText() +
					(h.dvRelatchWired.load(std::memory_order_acquire) ? "" : " (relatch not wired in this build)");
				std::lock_guard<std::mutex> lock(h.statusMutex);
				h.driveStatus.swap(text);
			}

			// The kinds the host can carry out in this build; the others are refused visibly.
			bool InjectKindAvailable(const std::string& args)
			{
				const size_t end = args.find_first_of(" \t");
				const std::string kind = args.substr(0, end);
				return kind == "minor" || kind == "full";
			}

			struct HostResyncImpl final : HostResync
			{
				using HostResync::HostResync;
				// Render-thread only: dedicated Indicator for seal-only mode (resync_event=off + analysis_lane=on)
				// so FrameSeal runs without activating VpResync::Shadow (zero OnEnqueue, zero shadow logs).
				std::shared_ptr<VpIndicator::Indicator> sealOnlyIndicator;
			};

			void EnsureSealOnlyIndicator(HostResyncImpl& h, size_t framesInFlight)
			{
				const size_t want = VpIndicator::Indicator::RequiredCapacity(framesInFlight);
				if (!h.sealOnlyIndicator || want > h.sealOnlyIndicator->Capacity())
				{
					const std::shared_ptr<VpIndicator::Indicator> next =
						std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), want);
					if (h.sealOnlyIndicator)
						h.sealOnlyIndicator->HandOverTo(next);
					h.sealOnlyIndicator = next;
				}
			}

			// B10 M-1 / W6-CARBON BLK-01 / P-11 (S-3a): apply effective resync mode from configuredMode, originalPathway, and lane sealDemanded.
			// Render-thread only (called under stateMutex from OnLifecycle / OnFrame / render-thread Reconcile).
			// Strictly separates Driving() (configuredMode == Mode::On && !originalPathway), Shadow detector (configuredMode != Mode::Off && !originalPathway),
			// and Sealing() (Driving() || (!originalPathway && sealDemanded)). Under resync_event=off with sealDemanded, Shadow stays Mode::Off (zero
			// OnEnqueue, zero shadow logging) while FrameSeal runs on a dedicated seal-only Indicator.
			void ApplyResyncMode(HostResync& h)
			{
				if (!h.HostAlive())
					return;   // R7-s10-L1: teardown parked this state; shadow / drive are gone
				const VpResync::Shadow::Mode effective = h.originalPathway.load(std::memory_order_acquire)
					? VpResync::Shadow::Mode::Off
					: h.configuredMode;
				h.mode = effective;
				size_t capacity = h.queueCapacity.load(std::memory_order_acquire);
				if (capacity == 0)
					capacity = AlphaQueuePolicy::HardCapacity(AlphaQueuePolicy::DEFAULT_DESIRED_DEPTH);   // until the queue reports its own
				h.configuredCapacity = capacity;
				const size_t inFlight = FramesInFlight(capacity, static_cast<size_t>((std::max)(0, h.motionAheadFrames)), 0, 2, 0);
				if (h.mode != VpResync::Shadow::Mode::Off)
					h.shadow.SetLogger([](const std::string& text) { DebugLog::Log("%s", text.c_str()); });
				else
					h.shadow.SetLogger(nullptr);
				// Frames in flight: queue capacity + motion look-ahead + render-ahead 2 + this frame (as before).
				h.shadow.Configure(h.mode, inFlight);
				h.drivingCached.store(h.shadow.Driving(), std::memory_order_release);
				HostResyncImpl& impl = static_cast<HostResyncImpl&>(h);
				// Use dedicated seal-only Indicator whenever Sealing() without Driving() (both resync_event=off and
				// resync_event=shadow with analysis_lane demand) so Shadow's own Indicator stays unobserved until `on`,
				// allowing shadow -> on transitions to register ResyncDrive/DV/motion readers cleanly without rejections.
				if (!h.shadow.Driving() && h.Sealing())
					EnsureSealOnlyIndicator(impl, inFlight);
				else
					impl.sealOnlyIndicator.reset();
				if (h.shadow.Driving())
				{
					// If entering Driving() while FrameSeal already holds this Indicator from seal-only mode,
					// register resync-drive / dv / motion readers on it now (a fresh Indicator triggers providers at next Seal).
					if (const std::shared_ptr<VpIndicator::Indicator> ind = h.shadow.GetIndicator())
					{
						if (h.seal.Current() == ind)
						{
							h.drive.RegisterOn(ind);
							h.dv.RegisterOn(ind);
							if (!h.motionBound)
							{
								h.motionBound = VpMotion::VectorEngine::RegisterResyncFor(h.host, ind);
								if (h.motionBound)
									h.motionReadersOn = ind;
							}
						}
					}
				}
				else
				{
					h.drive.Detach();   // R3: the readers' pending changes are dropped when not `on`
					(void)h.dv.Take();  // drop any latched DV pending mask when leaving Driving()
					if (h.motionBound)   // W1-C2a A1: off again: the motion epoch is immediate again (never deferred to a seal that will not come)
						VpMotion::VectorEngine::BindResyncFor(h.host, nullptr);
					h.motionBound = false;
					h.stormHeld.store(false, std::memory_order_release);
				}
			}
		}

		// ---- HostResync ---------------------------------------------------------------------------
		HostResync::HostResync(const void* hostKey, VpResync::Shadow& shadowRef, VpResync::Drive& driveRef)
			: host(hostKey), shadow(shadowRef), drive(driveRef)
		{
			drivingCached.store(shadow.Driving(), std::memory_order_release);
			for (size_t i = 0; i < kSourceTimeRing; ++i)
			{
				ringSeq[i].store(0, std::memory_order_relaxed);
				ringSeconds[i].store(-1.0, std::memory_order_relaxed);
			}
			metrics.SetSink([](const std::string& line) { DebugLog::Log("%s", line.c_str()); });
			metrics.SetVectorsRequired(false);   // no vector consumer reports validity yet (P5a)
			metrics.AddReader(VpDvResync::Reader::kName);

			// The one seal (G3): providers in order, then subscribers in order. Render thread only.
			// W6-CARBON BLK-01: resync-drive / dv-metadata / motion providers & subscribers stay strictly gated on shadow.Driving()
			// so seal-only mode (analysis_lane demand under resync_event=off|shadow) seals the lane without activating ResyncDrive.
			seal.AddProvider("resync-drive", [this](const std::shared_ptr<VpIndicator::Indicator>& ind)
				{
					if (HostAlive() && shadow.Driving())
						drive.RegisterOn(ind);
				});
			seal.AddProvider(VpDvResync::Reader::kName, [this](const std::shared_ptr<VpIndicator::Indicator>& ind)
				{
					if (HostAlive() && shadow.Driving())
						dv.RegisterOn(ind);
				});
			// W1-C2a A1 (doc 88 gap 1): motion joins the coordinator. The engine's MotionValidity::State is bound to this era's
			// Indicator and its motion readers registered (RegisterOn, shared_ptr form): pairs spanning a FULL are refused by
			// PairValidAt and the deferred causes move the epoch at the seal. Runs only inside Seal while Driving() (`on`).
			// SetVectorsRequired stays false: no vector consumer reports OnVectorsValid yet.
			seal.AddProvider("motion", [this](const std::shared_ptr<VpIndicator::Indicator>& ind)
				{
					if (!(HostAlive() && shadow.Driving()))
						return;
					// If returning on -> shadow -> on over the same Indicator where motion readers are already
					// registered, rebind without calling Register again on an already-observed Indicator.
					if (ind && motionReadersOn.lock() == ind)
					{
						motionBound = VpMotion::VectorEngine::BindResyncFor(host, ind);
						motionNoEngineNow.store(!motionBound, std::memory_order_relaxed);
						return;
					}
					motionBound = VpMotion::VectorEngine::RegisterResyncFor(host, ind) && ind != nullptr;
					if (motionBound)
						motionReadersOn = ind;
					else
					{
						motionReadersOn.reset();
						motionNoEngine.fetch_add(1, std::memory_order_relaxed);
					}
					motionNoEngineNow.store(!motionBound, std::memory_order_relaxed);
				});
			seal.Subscribe("resync-drive", [this](const std::shared_ptr<VpIndicator::Indicator>& ind, uint64_t seq, VpIndicator::CounterMask changed)
				{ if (HostAlive() && shadow.Driving()) drive.OnObserved(ind, seq, changed); });
			// The DV reader acts inside the seal, before the FULL is known to the metrics: its acts are
			// replayed by the metrics subscriber after the event is recorded.
			auto acts = std::make_shared<std::vector<std::pair<std::string, uint64_t>>>();
			dv.SetActObserver([acts](const char* name, uint64_t seq) { acts->emplace_back(name ? name : "", seq); });
			seal.Subscribe("event-metrics", [this, acts](const std::shared_ptr<VpIndicator::Indicator>& ind, uint64_t seq, VpIndicator::CounterMask changed)
				{
					if (!(HostAlive() && shadow.Driving()))
					{
						acts->clear();
						return;
					}
					if (ind && (changed & VpIndicator::Bit(VpIndicator::kFull)) != 0)
					{
						VpResync::Cause cause = VpResync::Cause::None;
						if (!ind->LastCauseIn(VpIndicator::kFull, lastSealedSeq, seq, cause))
							cause = VpResync::Cause::None;
						metrics.OnEvent(seq, VpResync::Level::Full, cause, 0, lastInjectSeq == seq);
					}
					for (const auto& a : *acts)
						metrics.OnReaderAct(a.first.c_str(), a.second);
					acts->clear();
					metrics.SetFrameRate(measuredRateHz.load(std::memory_order_relaxed));
					const double source = SourceSecondsOf(seq);
					metrics.OnSealed(ind, seq, changed, source >= 0.0 ? source * 1000.0 : 0.0);
				});
		}

		void HostResync::NoteSourceSeconds(uint64_t seq, double seconds)
		{
			const size_t i = static_cast<size_t>(seq % kSourceTimeRing);
			ringSeq[i].store(0, std::memory_order_relaxed);
			ringSeconds[i].store(seconds, std::memory_order_relaxed);
			ringSeq[i].store(seq, std::memory_order_release);
		}

		double HostResync::SourceSecondsOf(uint64_t seq) const
		{
			if (seq == 0)
				return -1.0;
			const size_t i = static_cast<size_t>(seq % kSourceTimeRing);
			if (ringSeq[i].load(std::memory_order_acquire) != seq)
				return -1.0;
			const double s = ringSeconds[i].load(std::memory_order_relaxed);
			return ringSeq[i].load(std::memory_order_acquire) == seq ? s : -1.0;
		}

		// ---- HostBinding --------------------------------------------------------------------------
		HostBinding::HostBinding(const void* host, VpResync::Shadow& shadow, VpResync::Drive& drive)
			: state_(std::make_shared<HostResyncImpl>(host, shadow, drive))
		{
			if (!host)
				return;
			{
				std::lock_guard<std::mutex> lock(SlotMutex());
				for (Slot& s : Slots())
				{
					if (s.state.expired() && s.key == nullptr)
					{
						s.key = host;
						s.state = state_;
						registered_ = true;
						return;
					}
				}
			}
			// Visible, never silent: the renderer's resync stays inert (as Off) and the log says why.
			Overflows().fetch_add(1, std::memory_order_relaxed);
			DebugLog::Log("Resync: host table full (%u renderers); resync stays off for this renderer", static_cast<unsigned>(kHostSlots));
		}

		HostBinding::~HostBinding()
		{
			if (!registered_)
				return;
			{
				std::lock_guard<std::mutex> lock(SlotMutex());
				for (Slot& s : Slots())
				{
					if (s.state.lock().get() == state_.get())
					{
						s.state.reset();
						s.key = nullptr;
						break;
					}
				}
			}
			// M1 / IN-A-10. Teardown order: (1) unregistered above, so no new section can start; (2) hostAlive = false, so a
			// stored copy used later takes the neutral path and never reaches the host's Shadow / Drive; (3) wait for the
			// sections already running (inSection == 0) so the host's Shadow / Drive are not destroyed under them.
			// The wait has NO bound and cannot hang on a leak: a section is one hook or status call that always returns,
			// and a leaked reader copy is a stored shared_ptr, which is not a section and does not hold inSection. The
			// 2 s mark is only a diagnostic (one log line); the wait goes on.
			state_->hostAlive.store(false, std::memory_order_release);
			state_->drivingCached.store(false, std::memory_order_release);
			constexpr std::chrono::milliseconds kSlowSectionMs(2000);
			const std::chrono::steady_clock::time_point slowAt = std::chrono::steady_clock::now() + kSlowSectionMs;
			bool slowLogged = false;
			// A teardown on a thread that is itself inside a section of this renderer cannot wait for that section (it would
			// wait for itself): it waits for the OTHER threads' sections only, counts the refusal (visible: Fallbacks line
			// resync_teardown_in_section) and parks the state like a leak, because that section's strong copy outlives us.
			const int ownSections = static_cast<int>(ThreadSectionsOn(state_.get()));
			while (state_->inSection.load(std::memory_order_acquire) > ownSections)
			{
				if (!slowLogged && std::chrono::steady_clock::now() >= slowAt)
				{
					slowLogged = true;
					SlowTeardownCount().fetch_add(1, std::memory_order_relaxed);
					DebugLog::Log("Resync: a reader section of a renderer is still running %lld ms after teardown began; "
						"waiting for it to finish", static_cast<long long>(kSlowSectionMs.count()));
				}
				std::this_thread::yield();
			}
			// A copy stored outside any section (a leaked reader copy) outlives this binding: count it, show it, and keep the
			// HostResync alive in a never-freed graveyard so that copy never sees its object freed. Its host references are
			// not reachable any more: every Shadow / Drive entry point checks hostAlive.
			if (ownSections > 0)
			{
				TeardownInSection().fetch_add(1, std::memory_order_relaxed);
				DebugLog::Log("Resync: a renderer teardown ran inside its own reader section; the state is parked, not freed");
				std::lock_guard<std::mutex> parkLock(LeakedStatesMutex());
				LeakedStates().push_back(std::move(state_));
			}
			else if (state_.use_count() > 1)
			{
				LeakedSnapshots().fetch_add(1, std::memory_order_relaxed);
				DebugLog::Log("Resync: a stored resync snapshot of a renderer outlived its teardown (a leaked reader copy); "
					"its HostResync is leaked on purpose and refuses host access");
				std::lock_guard<std::mutex> leakLock(LeakedStatesMutex());
				LeakedStates().push_back(std::move(state_));
			}
		}

		// ---- Lookup --------------------------------------------------------------------------------
		HostResync* ResyncExtension::For(const void* host)
		{
			// Non-owning raw pointer: the temporary Section releases its strong ref on return, so ~HostBinding
			// frees HostResync instead of parking it. Use only on-thread while HostBinding is live; else LookupFor().
			return SnapshotFor(host).get();
		}

		std::shared_ptr<HostResync> ResyncExtension::LookupFor(const void* host)
		{
			return SnapshotFor(host).Stored();
		}

		VpSeal::FrameSeal* ResyncExtension::SealFor(const void* host)
		{
			const Section h = SnapshotFor(host);
			return h ? &h->seal : nullptr;
		}

		void ResyncExtension::SetSealDemand(const void* host, bool wanted, bool applyOnRenderThread)
		{
			const Section h = SnapshotFor(host);
			if (!h || !h->HostAlive())
				return;
			// W6-CARBON MED-01: off-thread callers only record the atomic demand + modeDirty flag so
			// Shadow::Configure / drive.Detach never race render-thread readers; render-thread callers
			// (OnLifecycle / OnFrame / render-thread Reconcile) apply immediately under stateMutex.
			h->sealDemanded.store(wanted, std::memory_order_release);
			h->modeDirty.store(true, std::memory_order_release);
			if (applyOnRenderThread)
			{
				std::lock_guard<std::mutex> stateLock(h->stateMutex);
				if (!h->HostAlive())
					return;
				if (h->modeDirty.exchange(false, std::memory_order_acq_rel))
					ApplyResyncMode(*h);
			}
		}

		bool ResyncExtension::SealDemanded(const void* host)
		{
			const Section h = SnapshotFor(host);
			return h && h->sealDemanded.load(std::memory_order_acquire);
		}

		bool ResyncExtension::StormHeld(const void* host)
		{
			const Section h = SnapshotFor(host);
			return h && h->stormHeld.load(std::memory_order_acquire);
		}

		void ResyncExtension::SetDvRelatchWired(const void* host, bool wired)
		{
			const Section h = SnapshotFor(host);
			if (!h || !h->HostAlive())
				return;
			if (h->dvRelatchWired.exchange(wired, std::memory_order_acq_rel) != wired)
			{
				std::lock_guard<std::mutex> stateLock(h->stateMutex);
				if (!h->HostAlive())
					return;
				if (wired)
				{
					// Discard only stale pre-enable pending events from earlier sealed frames (seq < lastSealedSeq,
					// e.g. ancient seq=1 Start FULL) without swallowing a genuine same-frame transition event
					// (seq == lastSealedSeq, e.g. R12B -> R210 kFull or dv_display_mapping original -> vp kSettingsOutput).
					const VpDvResync::Reader::Pending& pending = h->dv.Peek();
					if ((pending.relatch || pending.hold) && pending.seq < h->lastSealedSeq)
						(void)h->dv.Take();
				}
				if (h->shadow.Driving())
					RefreshDriveStatus(*h);
			}
		}

		VpDvResync::Reader::Pending ResyncExtension::TakeDvPending(const void* host)
		{
			const Section h = SnapshotFor(host);
			if (!h || !h->HostAlive())
				return VpDvResync::Reader::Pending();
			std::lock_guard<std::mutex> stateLock(h->stateMutex);
			return h->HostAlive() && h->shadow.Driving() ? h->dv.Take() : VpDvResync::Reader::Pending();
		}

		size_t ResyncExtension::BoundHosts()
		{
			std::lock_guard<std::mutex> lock(SlotMutex());
			size_t n = 0;
			for (const Slot& s : Slots())
				if (!s.state.expired())
					++n;
			return n;
		}

		uint64_t ResyncExtension::LeakedSnapshotsAtTeardown() { return LeakedSnapshots().load(std::memory_order_relaxed); }
		void ResyncExtension::ResetLeakedSnapshotsForTest()
		{
			LeakedSnapshots().store(0, std::memory_order_relaxed);
			TeardownInSection().store(0, std::memory_order_relaxed);
			SlowTeardownCount().store(0, std::memory_order_relaxed);
		}
		uint64_t ResyncExtension::TeardownsInsideSection() { return TeardownInSection().load(std::memory_order_relaxed); }
		uint64_t ResyncExtension::SlowTeardowns() { return SlowTeardownCount().load(std::memory_order_relaxed); }
		unsigned long long ResyncExtension::BindOverflows() { return Overflows().load(std::memory_order_relaxed); }
		unsigned long long ResyncExtension::ContainedFaults(const void* host)
		{
			const Section h = SnapshotFor(host);
			return h ? h->faults.load(std::memory_order_relaxed) : Faults().load(std::memory_order_relaxed);
		}

		// ---- Settings and state (lifecycle) --------------------------------------------------------
		void ResyncExtension::OnLifecycle(RE::LifecycleFacts& f)
		{
			const Section h = SnapshotFor(f.host);
			if (!h || !h->HostAlive())
				return;
			switch (f.kind)
			{
			case RE::Lifecycle::SettingsApplied:
			{
				// subject = resync_event text, code = Original pathway, value = motion look-ahead frames.
				// Serialised with off-thread SetSealDemand under stateMutex (M-01).
				const char* raw = static_cast<const char*>(f.subject);
				std::lock_guard<std::mutex> stateLock(h->stateMutex);
				if (!h->HostAlive())
					return;
				const bool orig = f.code != 0;
				h->originalPathway.store(orig, std::memory_order_release);
				h->configuredMode = VpResync::ModeFromSetting(raw ? std::string(raw) : std::string(), orig);
				h->motionAheadFrames = static_cast<int>(f.value);
				h->modeDirty.store(false, std::memory_order_release);
				ApplyResyncMode(*h);
				break;
			}
			case RE::Lifecycle::StateRefused:
				switch (f.code)
				{
				case kRefusalInitRace: h->shadow.NoteRefusal(VpResync::RefusalReason::InitRace); break;
				case kRefusalSettingsRebuild: h->shadow.NoteRefusal(VpResync::RefusalReason::SettingsRebuild); break;
				default:
					if (f.subject && f.previous)
						h->shadow.NoteRefusal(VpResync::ClassifyStateRefusal(*static_cast<const VideoState*>(f.subject),
							*static_cast<const VideoState*>(f.previous)));
					break;
				}
				break;
			case RE::Lifecycle::StateAccepted:
				h->shadow.ArmInPlaceSourceChange(reinterpret_cast<uintptr_t>(f.subject));
				break;
			default:
				break;
			}
		}

		// ---- Ingress (capture / file thread, renderer queue mutex held) ----------------------------
		void ResyncExtension::OnIngress(RE::IngressContext& c)
		{
			const Section h = SnapshotFor(c.host);
			if (!h || !h->HostAlive() || !h->shadow.Active() || c.seq <= 0)
				return;   // Off builds no facts
			VpResync::EnqueueFacts facts;
			facts.sequence = static_cast<uint64_t>(c.seq);
			facts.queueGeneration = static_cast<uint64_t>(c.queueGeneration);
			facts.stateKey = c.stateKey;
			facts.formatKey = c.formatKey;
			facts.frameCounter = static_cast<uint64_t>(c.frameCounter);
			facts.timestampTicks = c.timestamp;
			facts.ticksPerSecond = c.ticksPerSecond;
			facts.gapBefore = c.gapBefore;
			facts.gapFrames = c.gapFrames;
			facts.gapCause = c.gapCause;
			facts.sourceDiscontinuity = c.discontinuity;
			facts.fileFrame = c.fromFile;
			facts.measuredRateHz = c.measuredRateHz;
			facts.overflowSuccessorSeq = static_cast<uint64_t>(c.overflowSuccessor);
			const double sourceSeconds = c.ticksPerSecond > 0 && c.timestamp != 0 ?
				static_cast<double>(c.timestamp) / static_cast<double>(c.ticksPerSecond) : -1.0;
			h->NoteSourceSeconds(facts.sequence, sourceSeconds);
			h->shadow.OnEnqueue(facts, SteadySeconds(), sourceSeconds);
			h->shadow.NoteEnqueued(facts.sequence);   // B2: the pulldown's cursor reads this frame's stamp next
			h->measuredRateHz.store(c.measuredRateHz, std::memory_order_relaxed);
			if (h->inject.Armed())
				h->inject.Release(sourceSeconds, facts.sequence);
		}

		// ---- Queue events --------------------------------------------------------------------------
		void ResyncExtension::OnQueue(const RE::QueueFacts& f)
		{
			const Section h = SnapshotFor(f.host);
			if (!h || !h->HostAlive())
				return;
			switch (f.kind)
			{
			case RE::QueueEvent::Flush:
				// Only the Flush: Reset / LiveQueueReset (P5a-rest, the motion invalidation requests at the top of
				// Reset / ResetLiveQueue, before the generation exists) are followed by this Flush from
				// BeginQueueGeneration, which carries the generation, capacity and reason; before P5a-rest they were
				// never raised, so arming on the Flush alone is today's behaviour.
				// BeginQueueGeneration (queue mutex held): arm the generation's FULL by its reason and keep the
				// real capacity for the ring (G5); the ring is resized on the render thread at the next seal.
				if (f.frames != 0)
					h->queueCapacity.store(f.frames, std::memory_order_release);
				h->shadow.ArmQueueGeneration(static_cast<uint64_t>(f.generation), f.text);
				break;
			case RE::QueueEvent::Drop:
				if (f.seq > 0 && (f.cause == kDropKeptRunHole || f.cause == kDropDriftDrop))   // other codes: not a resync slip (yet)
				{
					const double lookedUp = h->SourceSecondsOf(static_cast<uint64_t>(f.seq));
					const double srcSec = lookedUp >= 0.0 ? lookedUp : h->lastSealedSourceSeconds.load(std::memory_order_relaxed);
					h->shadow.OnLateSlip(f.cause == kDropKeptRunHole ? VpResync::Cause::KeptRunHole : VpResync::Cause::DriftDrop,
						static_cast<uint64_t>(f.seq), f.frames, SteadySeconds(), srcSec);
				}
				break;
			default:
				break;
			}
		}

		// ---- Frame begin: the one seal (render thread) ---------------------------------------------
		bool ResyncExtension::OnFrame(RE::FrameContext& c)
		{
			if (c.phase != RE::FramePhase::Begin)
				return false;
			const Section h = SnapshotFor(c.host);
			if (!h || !h->HostAlive())
				return false;
			std::lock_guard<std::mutex> stateLock(h->stateMutex);
			if (!h->HostAlive())
				return false;
			if (h->modeDirty.exchange(false, std::memory_order_acq_rel))
				ApplyResyncMode(*h);
			if (!h->HostAlive() || (!h->shadow.Active() && !h->Sealing()))
				return false;
			const uint64_t seq = c.seq > 0 ? static_cast<uint64_t>(c.seq) : 0;

			// The software trigger (armed only with VP_RESYNC_INJECT=1): minor / full at this frame.
			if (h->shadow.Active())
			{
				VpResync::ResyncInject::Request request;
				while (h->inject.Poll(request))
				{
					if (request.kind == VpResync::ResyncInject::Kind::Minor && seq != 0)
					{
						const double lookedUp = h->SourceSecondsOf(seq + 1);
						const double srcSec = lookedUp >= 0.0 ? lookedUp : h->lastSealedSourceSeconds.load(std::memory_order_relaxed);
						h->shadow.OnLateSlip(VpResync::Cause::GapOther, seq + 1, static_cast<uint32_t>(request.value), SteadySeconds(), srcSec);
					}
					else if (request.kind == VpResync::ResyncInject::Kind::Full && seq != 0)
					{
						if (const std::shared_ptr<VpIndicator::Indicator> ind = h->shadow.GetIndicator())
							h->lastInjectSeq = ind->Advance(VpIndicator::kFull, VpResync::Cause::QueueGenerationOther, seq + 1);
					}
					else
						h->injectUnavailable.fetch_add(1, std::memory_order_relaxed);
					DebugLog::Log("Resync inject: %s%s at seq %llu", VpResync::ResyncInject::KindName(request.kind),
						request.injected ? " (schedule)" : "", static_cast<unsigned long long>(seq));
				}
			}

			if (!h->Sealing())
				return false;   // Off / Shadow without lane seal demand: nothing is sealed

			// G5: the queue reported a capacity other than the ring was sized for: resize here, on the
			// render thread (Configure keeps the Indicator unless the ring must grow).
			HostResyncImpl& impl = static_cast<HostResyncImpl&>(*h);
			const bool driving = h->shadow.Driving();
			const size_t capacity = h->queueCapacity.load(std::memory_order_acquire);
			if (capacity != 0 && capacity != h->configuredCapacity)
			{
				h->configuredCapacity = capacity;
				const size_t inFlight = FramesInFlight(capacity, static_cast<size_t>((std::max)(0, h->motionAheadFrames)), 0, 2, 0);
				if (h->shadow.Active())
					h->shadow.Configure(h->mode, inFlight);
				if (!driving)
					EnsureSealOnlyIndicator(impl, inFlight);
			}
			if (!driving && !impl.sealOnlyIndicator)
			{
				const size_t cap = h->configuredCapacity != 0
					? h->configuredCapacity
					: AlphaQueuePolicy::HardCapacity(AlphaQueuePolicy::DEFAULT_DESIRED_DEPTH);
				EnsureSealOnlyIndicator(impl, FramesInFlight(cap, static_cast<size_t>((std::max)(0, h->motionAheadFrames)), 0, 2, 0));
			}

			// W1-C2a A1: `on` again over the era the motion readers were registered on (FrameSeal runs providers only on a new era):
			// bind the engine's validity again. A new era binds in the provider.
			if (driving && !h->motionBound)
			{
				const std::shared_ptr<VpIndicator::Indicator> readersOn = h->motionReadersOn.lock();
				if (readersOn && readersOn == h->seal.Current() && readersOn == h->shadow.GetIndicator())
					h->motionBound = VpMotion::VectorEngine::BindResyncFor(h->host, readersOn);
				if (!h->HostAlive())
					return false;
			}
			const uint32_t erasBefore = h->seal.Eras();
			if (seq != 0 && seq == h->lastSealedSeq)
				return false;   // W23-BLOCKER1: cadenceRepeat keeps seq sealed without duplicating Begin
			const std::shared_ptr<VpIndicator::Indicator> sealInd = driving
				? h->shadow.GetIndicator()
				: impl.sealOnlyIndicator;
			h->seal.Seal(sealInd, seq);
			if (!h->HostAlive())
				return false;   // R7-s10-L1: a subscriber may have torn down HostBinding (and freed shadow / drive) inside Seal
			if (seq != 0)
				h->lastSealedSeq = seq;
			if (h->shadow.Active())
			{
				const double source = h->SourceSecondsOf(seq);
				if (source >= 0.0)
					h->lastSealedSourceSeconds.store(source, std::memory_order_relaxed);
				if (h->shadow.StormSourceTime() && source >= 0.0)
					h->shadow.AdvanceStormClock(source);
				const double renderSeconds = h->shadow.StormSourceTime() ? h->lastSealedSourceSeconds.load(std::memory_order_relaxed) : SteadySeconds();
				h->stormHeld.store(driving && h->shadow.StormHold(renderSeconds), std::memory_order_release);
			}
			else
			{
				h->stormHeld.store(false, std::memory_order_release);
			}
			const std::shared_ptr<VpIndicator::Indicator>& current = h->seal.Current();
			h->sealLateProviders.store(h->seal.LateProviders(), std::memory_order_relaxed);
			h->sealRejectedReaders.store(current ? current->RejectedReaders() : 0u, std::memory_order_relaxed);
			if (driving && (h->seal.Eras() != erasBefore || h->seal.Seals() % kStatusEvery == 1))
				RefreshDriveStatus(*h);
			return false;   // observation only: never a take-over
		}

		// ---- Signal rate (pulldown) ----------------------------------------------------------------
		double ResyncExtension::OnResolve(RE::Resolve kind, const RE::Context& ctx, double billValue)
		{
			if (kind != RE::Resolve::SourceSignalRate)
				return billValue;
			const Section h = SnapshotFor(ctx.host);
			return h && h->HostAlive() ? VpResync::PulldownSignalHz(h->shadow, billValue) : billValue;   // Off / Shadow: billValue
		}

		// ---- Status --------------------------------------------------------------------------------
		void ResyncExtension::OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& lines, const char* worker, const char*)
		{
			if (kind == RE::StatusKind::WorkerFault)
			{
				if (worker && std::strcmp(worker, Name()) == 0)
				{
					const Section fh = SnapshotFor(ctx.host);
					(fh ? fh->faults : Faults()).fetch_add(1, std::memory_order_relaxed);
				}
				return;
			}
			const Section h = SnapshotFor(ctx.host);
			if ((ctx.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(ctx.host)) ||
				(h && h->originalPathway.load(std::memory_order_acquire)))
				return;
			if (kind == RE::StatusKind::Fallbacks)
			{
				// Visible in every mode (no silent fallbacks): contained throws, and a renderer left without state.
				const unsigned long long faults = h ? h->faults.load(std::memory_order_relaxed) : Faults().load(std::memory_order_relaxed);
				if (faults != 0)
					lines.push_back("resync_fault (" + std::to_string(faults) + " resync callback exception(s) contained; resync may be incomplete)");   // W1-C2a A5: one FallbackStatus id
				const uint64_t leaked = LeakedSnapshots().load(std::memory_order_relaxed);
				const uint64_t inside = TeardownInSection().load(std::memory_order_relaxed);
				const uint64_t slow = SlowTeardownCount().load(std::memory_order_relaxed);
				if (inside != 0)
					lines.push_back("resync_teardown_in_section (" + std::to_string(inside) +
						" renderer teardown(s) ran inside their own reader section; the state was parked, not freed)");
				if (slow != 0)
					lines.push_back("resync_slow_teardown (" + std::to_string(slow) +
						" renderer teardown(s) waited over 2 s for an active reader section to finish)");
				if (leaked != 0)
					lines.push_back("resync_leaked_snapshot (" + std::to_string(leaked) +
						" renderer teardown(s) ended with a resync snapshot still held; a reader leaked it)");
				if (Overflows().load(std::memory_order_relaxed) != 0 && ctx.host && !h)
					lines.push_back("resync_host_table: no resync state for this renderer (host table full); resync is off");
			}
			if (!h || !h->HostAlive())
				return;
			if (kind == RE::StatusKind::Lines)
			{
				std::string status, events;
				if (h->shadow.StatusLine(status, SteadySeconds()))   // false in Off: no shadow row
				{
					if (!h->shadow.Driving() && h->Sealing())
						status += " (seal raised by analysis_lane)";
					lines.push_back(std::string(kStatusLineKey) + "=" + status);
				}
				else if (h->Sealing())
				{
					// B10 M-1: resync_event=off with analysis_lane=on seals without running Shadow; disclose honestly.
					lines.push_back(std::string(kStatusLineKey) + "=off (seal raised by analysis_lane)");
				}
				if (h->shadow.EventLines(events))
				{
					if (h->shadow.Driving())
					{
						std::lock_guard<std::mutex> lock(h->statusMutex);
						if (!h->driveStatus.empty())
							events += " | " + h->driveStatus;
					}
					const unsigned long long absorbs = h->pulldownAbsorbs.load(std::memory_order_relaxed);
					const unsigned long long drops = h->pulldownLockDrops.load(std::memory_order_relaxed);
					if (h->shadow.Driving() && (absorbs != 0 || drops != 0))
						events += " | pulldown: " + std::to_string(absorbs) + " seek(s) absorbed, " + std::to_string(drops) + " rate lock drop(s)";
					const unsigned long long noEngine = h->motionNoEngine.load(std::memory_order_relaxed);
					if (h->shadow.Driving() && noEngine != 0)
						events += " | motion: " + std::to_string(noEngine) + " era(s) with no vector engine";
					const std::string inject = h->inject.StatusText();
					if (!inject.empty())
					{
						events += " | " + inject;
						const unsigned long long refused = h->injectUnavailable.load(std::memory_order_relaxed);
						if (refused != 0)
							events += "; " + std::to_string(refused) + " request(s) not available in this build";
					}
					lines.push_back(std::string(kEventsLineKey) + "=" + events);
				}
			}
			else if (kind == RE::StatusKind::Fallbacks && h->shadow.Driving())
			{
				std::string storm;
				const double renderSeconds = h->shadow.StormSourceTime() ? h->lastSealedSourceSeconds.load(std::memory_order_relaxed) : SteadySeconds();
				if (h->shadow.StormNotice(storm, renderSeconds))
					lines.push_back("resync_storm: " + storm);
				const FallbackCatalog::Decision sealFallback = FallbackCatalog::ResyncSeal(0,
					h->sealLateProviders.load(std::memory_order_relaxed), h->sealRejectedReaders.load(std::memory_order_relaxed));
				if (sealFallback.engaged)
					lines.push_back(sealFallback.id + ": " + sealFallback.reason);
				// W1-C2a A1: an era with no vector engine leaves motion out of the coordinator (no silent fallbacks). One FallbackStatus id.
				if (h->motionNoEngineNow.load(std::memory_order_relaxed))
					lines.push_back("resync_motion: no vector engine for this renderer at the era start; motion epochs immediate until the next era (" +
						std::to_string(h->motionNoEngine.load(std::memory_order_relaxed)) + " era(s) so far)");
			}
		}

		// ---- Command: resync.inject (module "resync" + "inject <args>", or module "resync.inject" + "<args>")
		bool ResyncExtension::OnCommand(const RE::Context& ctx, const char* module, const char* command, std::string& reply)
		{
			if (!module || !command)
				return false;
			std::string args;
			if (std::strcmp(module, "resync.inject") == 0)
				args = command;
			else if (std::strcmp(module, "resync") == 0 && std::strncmp(command, "inject", 6) == 0 &&
				(command[6] == '\0' || command[6] == ' '))
				args = command[6] == ' ' ? std::string(command + 7) : std::string();
			else
				return false;
			const Section h = SnapshotFor(ctx.host);
			if (!h || !h->HostAlive())
			{
				reply = "error: no renderer";
				return true;
			}
			if (!h->inject.Armed())
			{
				reply = h->inject.Invoke("resync.inject", args);   // "not armed"
				return true;
			}
			if (!h->shadow.Active())
			{
				reply = "error: resync_event is off (inject needs shadow or on)";
				return true;
			}
			if (!InjectKindAvailable(args))
			{
				// seek/reset/inplace/rebuild need the renderer control hook; the adapter kinds need the capture
				// formatter extension (P13). Refused visibly instead of queued and never carried out.
				h->injectUnavailable.fetch_add(1, std::memory_order_relaxed);
				reply = "error: not available in this build: " + args.substr(0, args.find(' '));
				return true;
			}
			reply = h->inject.Invoke("resync.inject", args);
			return true;
		}

		void* ResyncExtension::Query(const char* iid)
		{
			return iid && std::strcmp(iid, kQueryId) == 0 ? static_cast<void*>(this) : nullptr;
		}

		// ---- Pulldown cursor (capture thread) ------------------------------------------------------
		PulldownStep PulldownResyncStep(const void* host, bool resetRequest, bool liveResetRequest, uint64_t queueGeneration)
		{
			PulldownStep step;
			const Section h = SnapshotFor(host);
			VpIndicator::CounterMask changed = 0;
			VpResync::PulldownResyncAction action;
			bool edge = false;
			if (h && h->HostAlive())
			{
				step.driving = h->shadow.Driving();
				edge = h->pulldownModeEdge.Consume(step.driving);   // left `on` (off or shadow): one reset
				const uint64_t cursorSeq = h->shadow.PulldownCursorSeq();
				if (step.driving && cursorSeq != 0)
				{
					if (const std::shared_ptr<VpIndicator::Indicator> indicator = h->shadow.GetIndicator())
					{
						// A new era (Configure rebuilt the Indicator) only re-latches, whichever side of the
						// enqueue the render thread's rebuild lands on: deterministic, no reset from the restart.
						if (h->pulldownEra != indicator->Era())
						{
							h->pulldownCursor.Reset();
							h->pulldownEra = indicator->Era();
							h->pulldownPreAbsorbedGen = 0;
						}
						const bool latched = h->pulldownCursor.Has();
						const uint64_t fromSeq = h->pulldownSeq;
						changed = h->pulldownCursor.Advance(*indicator, cursorSeq);
						h->pulldownSeq = cursorSeq;
						if (!latched)
							changed = 0;   // the first read only latches (no action on entering `on`)
						else if (changed != 0)
						{
							// The cadence-class row is the detector's own lock-resolution law (RelatchSignalHz), so the
							// policy gets no class function: a timing event only re-derives the rate (P6-PULLDOWN).
							action = VpResync::PulldownResyncPolicy::DecideFromIndicator(*indicator, fromSeq, cursorSeq, changed,
								false, 0.0, 0.0, VpResync::PulldownResyncPolicy::ClassFn());
						}
					}
				}
				else if (h->pulldownCursor.Has())
				{
					h->pulldownCursor.Reset();   // left `on`: a later `on` latches afresh
					h->pulldownPreAbsorbedGen = 0;
				}
			}
			if (!step.driving)
				resetRequest = resetRequest || liveResetRequest;
			if (resetRequest || edge || action.reset)
			{
				step.reset = true;
				// The request's own FULL (the new generation's first frame) must not reset it again.
				if (h)
				{
					h->pulldownPreAbsorbedGen = 0;
					if (resetRequest)
						h->pulldownCursor.Reset();
				}
				return step;
			}
			if (action.absorb && h && h->pulldownPreAbsorbedGen != 0)
			{
				h->pulldownPreAbsorbedGen = 0;
				action.absorb = false;
			}
			if (step.driving && liveResetRequest)
			{
				step.absorb = true;
				if (h)
				{
					h->pulldownPreAbsorbedGen = queueGeneration != 0 ? queueGeneration : 1;
					h->pulldownAbsorbs.fetch_add(1, std::memory_order_relaxed);
				}
				return step;
			}
			if (action.absorb)
			{
				step.absorb = true;
				if (h)
					h->pulldownAbsorbs.fetch_add(1, std::memory_order_relaxed);
				return step;
			}
			step.relatchTiming = action.rederiveHz;
			return step;
		}

		void NotePulldownLockDrop(const void* host)
		{
			if (const Section h = SnapshotFor(host))
				h->pulldownLockDrops.fetch_add(1, std::memory_order_relaxed);
		}

		void RegisterResyncExtension()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new ResyncExtension()));
		}
	}
}
