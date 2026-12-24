// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "CameraLinkCore.h"

#include "CameraDump.h"
#include "CameraRecordPool.h"
#include "CameraUsable.h"

#include <VP-V/core/PassTimerInbox.h>

#ifdef _WIN32
#include <d3d11.h>
#include <dxgi.h>
#include <libplacebo/d3d11.h>
#include <wrl/client.h>
#endif

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>

namespace CameraLink
{
	namespace
	{
		constexpr double kHoldSeconds = 0.5;   // same measured interval as the ambiguity engage time
		constexpr uint64_t kMaxFieldsPerPump = 16;
		constexpr uint64_t kSeedPendingFrames = 16;   // AHEAD FIT: a seed fallback copy not back after this many frames is given up
		constexpr size_t kAheadQueue = 16;            // AHEAD FIT: the fit queue (the P2 slot holds 16 pairs: the deepest lead)
		constexpr size_t kAheadPool = 32;             // AHEAD FIT: records live from the ahead submit to the lag bridge's seal

		std::string TracePath()
		{
#ifdef _WIN32
			char* v = nullptr;
			size_t n = 0;
			std::string s;
			if (_dupenv_s(&v, &n, "VP_CAMERA_FIT_TRACE") == 0 && v)
			{
				s = v;
				free(v);
			}
			return s;
#else
			const char* v = std::getenv("VP_CAMERA_FIT_TRACE");
			return v ? std::string(v) : std::string();
#endif
		}
	}

	CameraLinkCore::CameraLinkCore(FrameAnalysis::Store& store) : m_store(store), m_sealToStore(store)
	{
		m_readerTarget->core = this;
		ClearAheadMarks();
	}

	CameraLinkCore::~CameraLinkCore()
	{
		{
			std::lock_guard<std::mutex> lock(m_readerTarget->mutex);
			m_readerTarget->core = nullptr;
		}
		Teardown();
	}

	void CameraLinkCore::ClearAheadMarks()
	{
		for (size_t i = 0; i < kAheadMarks; ++i)
		{
			m_onTimeMark[i].store(0, std::memory_order_relaxed);
			m_aheadAsked[i].store(0, std::memory_order_relaxed);
			m_sealVerdict[i].store(0, std::memory_order_relaxed);
		}
		m_retired.assign(kAheadMarks, 0);
	}

	void CameraLinkCore::Teardown()
	{
		// Stop the thread first: it uses the pool, the producer and the table.
		if (std::shared_ptr<CameraFitWorker> oldWorker = std::atomic_exchange(&m_worker, std::shared_ptr<CameraFitWorker>()))
		{
			oldWorker->Stop();
			oldWorker.reset();
		}
		m_smoother.reset();
		std::unique_ptr<CameraFitProducer> oldProducer;
		{
			std::lock_guard<std::mutex> lock(m_readerTarget->mutex);
			oldProducer = std::move(m_producer);
		}
		oldProducer.reset();
		m_pool.reset();
		m_ring.reset();
		m_sealedMark.clear();
		m_requestedAt.clear();
		m_lastRequestedField = 0;
		m_lastSubmittedSeq = 0;
		m_smootherResetPending.store(false, std::memory_order_relaxed);
		m_activeResyncGen.store(0, std::memory_order_relaxed);
		m_aheadNext = 0;
		m_aheadRefusedSeq = 0;
		m_seedPending.clear();
		ClearAheadMarks();
		std::lock_guard<std::mutex> lock(m_traceMutex);
		if (m_trace.is_open())
			m_trace.close();
	}

	void CameraLinkCore::OnSettings(const CameraLinkSettings& s)
	{
		m_settings = s;
		m_active = s.p7Wanted;
		if (!m_active)
			Teardown();
		std::lock_guard<std::mutex> lock(m_statusMutex);
		m_facts.graphHasP7 = s.p7Wanted;
		m_facts.laneDepthZero = s.p7Wanted && s.laneDepthZero;
	}

	void CameraLinkCore::DetachGraph()
	{
		Teardown();
	}

	void CameraLinkCore::AttachGraph(VpSkeleton::SlotTable* table, VpSkeleton::CpuBuffers* p7Bytes, VpIndicator::Indicator* indicator)
	{
		AttachLease(VpSkeleton::LaneLease::Borrow(table, p7Bytes, indicator), VpSkeleton::LaneLeaseSource());
	}

	void CameraLinkCore::AttachLane(VpSkeleton::LaneLeaseSource source)
	{
		const VpSkeleton::LaneLease first = source ? source() : VpSkeleton::LaneLease();
		AttachLease(first, std::move(source));
	}

	void CameraLinkCore::OnLaneRebound()
	{
		// A rebuilt graph can size the P7 ring differently: the seal marks follow it (the pool keeps its own capacity).
		const std::shared_ptr<CameraFitWorker> w = WorkerShared();
		const VpSkeleton::LaneLease l = w ? w->Lease() : VpSkeleton::LaneLease();
		VpSkeleton::SlotSet* set = l.table ? l.table->Find(VpSkeleton::kP7CameraFit) : nullptr;
		if (set && set->Ring() != m_sealedMark.size())
			m_sealedMark.assign(set->Ring(), ~uint64_t(0));
	}

	void CameraLinkCore::AttachLease(const VpSkeleton::LaneLease& first, VpSkeleton::LaneLeaseSource source)
	{
		Teardown();
		VpSkeleton::SlotTable* table = first.table;
		if (!m_active || !table || !table->Find(VpSkeleton::kP7CameraFit))
			return;
		const size_t ring = table->Find(VpSkeleton::kP7CameraFit)->Ring();
		const bool ahead = AheadActive();
		m_pool.reset(new CameraRecordPool((std::max)((std::max)(static_cast<size_t>(ring), m_settings.poolRing), ahead ? kAheadPool : size_t(0))));
		m_sealedMark.assign(ring, ~uint64_t(0));
		std::unique_ptr<CameraFitProducer> producer(new CameraFitProducer(m_settings.fit, &m_counters));
		if (m_haveTiming)
		{
			producer->SetTimingFacts(m_timing);
			producer->NoteTiming();
		}
		{
			std::lock_guard<std::mutex> lock(m_readerTarget->mutex);
			m_producer = std::move(producer);
		}
		if (m_settings.p9Wanted)
			m_smoother.reset(new CameraSmoother(m_settings.laneDepthZero ? 0 : m_settings.p9LaneLead));
		CameraFitEnv env;
		env.lease = first;
		env.leaseSource = std::move(source);
		env.pool = m_pool.get();
		env.counters = &m_counters;
		env.queueCapacity = ahead ? (std::max)(m_settings.queueCapacity, kAheadQueue) : m_settings.queueCapacity;
		env.aheadMode = ahead;
		env.onTimeSource = ahead ? m_onTimeSource : VpSkeleton::LaneLeaseSource();
		env.fieldLeaseSource = m_fieldBridgeSource;
		env.fieldOnTimeSource = ahead ? m_fieldOnTimeSource : VpSkeleton::LaneLeaseSource();
		env.p2Epoch = ahead ? m_p2Epoch : std::function<uint64_t()>();
		env.aheadGlobal = ahead ? m_aheadGlobal : std::function<void(AheadCopy&)>();
		env.gpuPhotometric = !m_settings.deterministic;   // CE-R3-GPU-FORM: lazy GPU R3 on worker thread only when camera is active
		// H2: the R3 GPU device is made on the RENDER adapter (never the default adapter); asked lazily on the fit thread.
		const std::shared_ptr<RenderAdapterState> adapterState = m_adapterState;
		env.renderAdapter = [adapterState](uint32_t* low, int32_t* high, std::string* name) {
			std::lock_guard<std::mutex> lock(adapterState->mutex);
			if (!adapterState->have)
				return false;
			*low = adapterState->luidLow;
			*high = adapterState->luidHigh;
			*name = adapterState->name;
			return true;
		};
		env.onResult = [this](const CameraFitJob& j, const CameraFitResult& r, PublishOutcome o) { OnResult(j, r, o); };
		std::shared_ptr<CameraFitWorker> worker = std::make_shared<CameraFitWorker>(*m_producer, env);
		std::atomic_store(&m_worker, worker);
		if (!m_settings.deterministic)
			worker->Start();   // the ONE thread, only because the graph contains P7
		const std::string path = TracePath();
		if (!path.empty())
		{
			std::lock_guard<std::mutex> lock(m_traceMutex);
			m_trace.open(path.c_str(), std::ios::out | std::ios::trunc);
			if (m_trace.is_open())
				m_trace << "seq,pairFrom,pairTo,pairSeconds,reason,confidence,type,params,costUs,late,published\n";
		}
		if (m_gpu && m_settings.readbackEntries >= 3)
			m_ring.reset(new FieldReadbackRing(m_gpu, static_cast<int>(m_settings.readbackEntries), m_log));
		else if (m_gpu)
			m_ring.reset(new FieldReadbackRing(m_gpu, 3, m_log));
	}

	void CameraLinkCore::SetTimingFacts(const TimingFacts& f)
	{
		m_timing = f;
		m_haveTiming = true;
		if (m_producer)
			m_producer->SetTimingFacts(f);
	}

	void CameraLinkCore::OnIndicatorReset()
	{
		std::lock_guard<std::mutex> lock(m_readerTarget->mutex);
		if (m_producer)
			m_producer->NoteReset();
		m_smootherResetPending.store(true, std::memory_order_release);
	}

	void CameraLinkCore::OnIndicatorRelatchTiming()
	{
		std::lock_guard<std::mutex> lock(m_readerTarget->mutex);
		if (m_producer)
			m_producer->NoteTiming();
	}

	int CameraLinkCore::RegisterReader(VpIndicator::Indicator& indicator)
	{
		const std::shared_ptr<ReaderTarget> target = m_readerTarget;
		CameraReaderHooks h;
		// F2: the hooks run inside Observe on the render thread; they only bump atomics. The worker resets the Fitter.
		// Capture the shared target (never raw `this`): the Indicator may outlive this CameraLinkCore on live toggle off.
		h.reset = [target]() {
			std::lock_guard<std::mutex> lock(target->mutex);
			if (!target->core)
				return;
			if (target->core->m_producer)
				target->core->m_producer->NoteReset();
			target->core->m_smootherResetPending.store(true, std::memory_order_release);
		};
		h.relatchTiming = [target]() {
			std::lock_guard<std::mutex> lock(target->mutex);
			if (target->core && target->core->m_producer)
				target->core->m_producer->NoteTiming();
		};
		return RegisterCameraReader(indicator, "camera-fit", h);
	}

	void CameraLinkCore::OnGpuCreated(pl_gpu gpu, pl_log log)
	{
		m_gpu = gpu;
		m_log = log;
#ifdef _WIN32
		{
			// H2: the render device's adapter (LUID + name), for the fit thread's R3 GPU device.
			bool have = false;
			uint32_t low = 0;
			int32_t high = 0;
			std::string name;
			const pl_d3d11 d3d = gpu ? pl_d3d11_get(gpu) : nullptr;
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC desc = {};
			if (d3d && d3d->device && SUCCEEDED(d3d->device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgi.GetAddressOf())))
				&& SUCCEEDED(dxgi->GetAdapter(adapter.GetAddressOf())) && SUCCEEDED(adapter->GetDesc(&desc)))
			{
				have = true;
				low = desc.AdapterLuid.LowPart;
				high = desc.AdapterLuid.HighPart;
				for (const wchar_t* p = desc.Description; *p; ++p)
					name += (*p < 128) ? static_cast<char>(*p) : '?';
			}
			std::lock_guard<std::mutex> lock(m_adapterState->mutex);
			m_adapterState->have = have;
			m_adapterState->luidLow = low;
			m_adapterState->luidHigh = high;
			m_adapterState->name = name;
		}
#endif
		if (m_active && m_pool && gpu && !m_ring)
			m_ring.reset(new FieldReadbackRing(gpu, (std::max<int>)(3, static_cast<int>(m_settings.readbackEntries)), log));
	}

	void CameraLinkCore::OnGpuReleased()
	{
		m_ring.reset();   // destructor tolerates copies in flight
		m_gpu = nullptr;
		{
			std::lock_guard<std::mutex> lock(m_adapterState->mutex);
			m_adapterState->have = false;
		}
	}

	void CameraLinkCore::StopWorker()
	{
		if (const std::shared_ptr<CameraFitWorker> w = std::atomic_load(&m_worker))
			w->Stop();
	}

	void CameraLinkCore::SubmitReady(const std::vector<std::shared_ptr<FieldCopy>>& ready, const FramePhaseFacts& f)
	{
		(void)f;
		const auto now = std::chrono::steady_clock::now();
		for (const std::shared_ptr<FieldCopy>& fc : ready)
		{
			// The readback latency (request -> ready): a measured wait, posted as camera.readback.
			const auto at = m_requestedAt.find(fc->seq);
			if (at != m_requestedAt.end())
			{
				const double latency = std::chrono::duration<double>(now - at->second).count();
				if (latency > 0)
					PassTimers::Inbox::Motion().PostCameraReadback(latency * 1000.0);   // camera.readback: a wait, never counted as work
				m_requestedAt.erase(at);
			}
			if (AheadActive())
			{
				// AHEAD FIT: a seed fallback copy is back; the ahead submissions that waited for it (fit order) continue.
				const auto pending = std::find(m_seedPending.begin(), m_seedPending.end(), fc->seq);
				if (pending == m_seedPending.end())
					continue;   // orphaned post-timeout seed readback: drop instead of submitting out-of-order
				m_seedPending.erase(pending);
				if (m_lastSubmittedSeq != 0 && fc->seq <= m_lastSubmittedSeq)
					continue;
				if (m_lastSubmittedSeq != 0 && fc->seq > m_lastSubmittedSeq + 1 && m_producer)
					m_producer->NoteReset();
				if (SubmitField(fc, f))
					m_counters.aheadSeedFallback.fetch_add(1, std::memory_order_relaxed);
				continue;
			}
			if (m_lastSubmittedSeq != 0 && fc->seq <= m_lastSubmittedSeq)
				continue;
			if (m_lastSubmittedSeq != 0 && fc->seq > m_lastSubmittedSeq + 1 && m_producer)
				m_producer->NoteReset();
			SubmitField(fc, f);
		}
	}

	bool CameraLinkCore::SubmitAheadField(std::shared_ptr<const FieldCopy> field, const AheadCopy* global)
	{
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		if (!worker || !field || field->origin != FieldOrigin::Ahead)
			return false;
		CameraFitJob job;
		job.seq = field->seq;
		job.field = field;
		job.stamp = field->stamp;
		job.ahead = true;
		job.outGridW = m_aheadGridW;   // the record's outputs on the consumer grid; the fit runs on the native cells
		job.outGridH = m_aheadGridH;
		PairDescription d;
		if (m_aheadFacts && !m_aheadFacts(*field, d))
			return false;
		job.facts = d.facts;
		job.uniqueFramesBetween = d.uniqueFramesBetween;
		job.haveTimestamps = d.haveTimestamps;
		job.tsFrom = d.tsFrom;
		job.tsTo = d.tsTo;
		job.facts.deadlineMicros = 0;   // as every job: no deadline in the Fitter (the history stays deterministic)
		if (global && global->globalValid && !job.facts.haveEngineGlobal)
		{
			job.facts.haveEngineGlobal = true;   // the ahead pair's own whole-frame motion (the render-time EngineGlobal does not exist yet)
			job.facts.engineGx = global->globalX;
			job.facts.engineGy = global->globalY;
		}
		if (!worker->Submit(job))
			return false;
		if (job.seq > m_lastSubmittedSeq)
			m_lastSubmittedSeq = job.seq;
		m_activeResyncGen.store(GenerationsOf(job.stamp), std::memory_order_release);
		m_counters.aheadSubmitted.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	bool CameraLinkCore::SubmitAheadCopy(std::shared_ptr<const AheadCopy> copy)
	{
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		if (!worker || !copy)
			return false;
		CameraFitJob job;
		job.seq = copy->seq;
		job.stamp = copy->stamp;
		job.ahead = true;
		job.aheadCopy = copy;
		job.outGridW = m_aheadGridW;
		job.outGridH = m_aheadGridH;
		PairDescription d;
		if (m_aheadFacts)
		{
			FieldCopy header;   // the pair's frames only: the facts read the frame-analysis store, not the vectors
			header.seq = copy->seq;
			header.pairFrom = copy->pairFrom;
			header.pairTo = copy->pairTo;
			header.origin = FieldOrigin::Ahead;
			if (!m_aheadFacts(header, d))
				return false;
		}
		job.facts = d.facts;
		job.uniqueFramesBetween = d.uniqueFramesBetween;
		job.haveTimestamps = d.haveTimestamps;
		job.tsFrom = d.tsFrom;
		job.tsTo = d.tsTo;
		job.facts.deadlineMicros = 0;
		if (!worker->Submit(job))
			return false;
		if (job.seq > m_lastSubmittedSeq)
			m_lastSubmittedSeq = job.seq;
		m_activeResyncGen.store(GenerationsOf(job.stamp), std::memory_order_release);
		m_counters.aheadSubmitted.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	bool CameraLinkCore::Retired(uint64_t seq) const
	{
		return !m_retired.empty() && m_retired[seq % m_retired.size()] == seq + 1;
	}

	void CameraLinkCore::MarkRetired(uint64_t seq)
	{
		if (!m_retired.empty())
			m_retired[seq % m_retired.size()] = seq + 1;
	}

	void CameraLinkCore::PollAhead()
	{
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		if (!AheadActive() || !worker || !m_pool)
			return;
		// A seed fallback is in flight: its frame must be fitted before any later ahead pair (the fit history is in frame order).
		if (!m_seedPending.empty())
			return;
		if (m_aheadNext == 0)
		{
			// Start after everything the render-time path already asked for: no frame is fitted twice.
			const uint64_t latest = m_engine ? m_engine->LatestVerifiedFieldSeq() : 0;
			m_aheadNext = (std::max)((std::max)(m_renderSeq, latest), m_lastRequestedField) + 1;
		}
		const VpSkeleton::LaneLease lease = worker->Lease();
		if (lease.indicator && lease.indicator->HandedOver())
			return;
		for (uint64_t k = 0; k < kMaxFieldsPerPump; ++k)
		{
			if (worker->Pending() >= kAheadQueue)
				break;   // back-pressure: ask again at the next phase (never a drop)
			const uint64_t seq = m_aheadNext;
			AheadCopy copy;
			const AheadRefusal r = m_aheadSource(seq, m_aheadConsistency, copy);
			if (r == AheadRefusal::NoPair)
				break;   // not computed yet: normal until the producer gets there; a frame the render reaches without one takes the seed
			if (r != AheadRefusal::None)
			{
				if (m_aheadRefusedSeq != seq)
				{
					m_aheadRefusedSeq = seq;   // counted once per frame; the frame takes the seed when the render reaches it
					(r == AheadRefusal::Incomplete ? m_counters.aheadIncomplete : r == AheadRefusal::EpochMoved ? m_counters.aheadEpochRace :
						m_counters.aheadLayout).fetch_add(1, std::memory_order_relaxed);
				}
				break;
			}
			// Audit F3: only the copy (and the epoch read) happen on the render thread; the conversion, the trust and the global run on
			// the camera worker.
			if (lease.indicator && lease.indicator->HandedOver())
				break;
			copy.stamp = lease.indicator ? lease.indicator->StampOf(seq) : VpIndicator::Stamp();
			if (lease.indicator && lease.indicator->HandedOver())
				break;
			if (!SubmitAheadCopy(std::make_shared<const AheadCopy>(std::move(copy))))
				break;   // facts refused or the queue is full (counted by the worker): the render-time path takes the frame
			m_aheadAsked[seq % kAheadMarks].store(seq + 1, std::memory_order_release);   // d = 0: asked in time (OnTimeRecord's causes a / b)
			++m_aheadNext;
		}
	}

	void CameraLinkCore::OnTimeSeal(uint64_t seq)
	{
		if (!AheadActive() || !m_onTimeSource || !m_pool)
			return;
		// Only the camera publishes P7 into the on-time target (it is declared published outside the lane, so the seal never live-fills
		// it): a Sealed P7(seq) there is this link's on-time record. The mark (set by the worker after its publish) catches a publish the
		// seal REJECTED; a mark still in flight when the seal accepted is covered by the Sealed state itself.
		const VpSkeleton::LaneLease l = m_onTimeSource();
		VpSkeleton::SlotSet* set = l.table ? l.table->Find(VpSkeleton::kP7CameraFit) : nullptr;
		bool sealed = set && set->StateOf(seq) == VpSkeleton::SlotState::Sealed;
		if (!sealed && m_onTimeMark[seq % kAheadMarks].load(std::memory_order_acquire) != seq + 1)
			return;   // nothing was published on time for this frame: the lag bridge seals it
		PoolEntry e;
		const bool have = m_pool->Get(seq, e, true);
		// Re-check at the seal: the stamp honoured at the publish against the frame's stamp now (a resync after the publish rejects it).
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		VpIndicator::Indicator* ind = l.indicator ? l.indicator : (worker ? worker->Lease().indicator : nullptr);
		if (sealed && have && e.haveHonoured && ind)
		{
			const VpIndicator::Stamp cur = ind->StampOf(seq);
			if (ind->HandedOver() || !VpIndicator::SameFor(e.honoured, cur, kP7StampMask))
				sealed = false;
		}
		if (sealed && have && P2Stale(e))
		{
			sealed = false;   // G-A3 at the seal: the P2 epoch moved since FlowOf served the pair
			m_counters.p2RefusedSeal.fetch_add(1, std::memory_order_relaxed);
		}
		if (sealed && have)
		{
			const bool accepted = m_sealToStore.OnSealed(seq, e.record);
			if (accepted && !m_sealedMark.empty())
				m_sealedMark[seq % m_sealedMark.size()] = seq;
			(accepted ? m_counters.sealedOk : m_counters.sealedLate).fetch_add(1, std::memory_order_relaxed);
			m_counters.onTimeSealed.fetch_add(1, std::memory_order_relaxed);
			m_sealVerdict[seq % kAheadMarks].store((seq + 1) * 2, std::memory_order_release);
		}
		else
		{
			m_counters.onTimeRejected.fetch_add(1, std::memory_order_relaxed);
			m_pool->Erase(seq);   // never served
			m_sealVerdict[seq % kAheadMarks].store((seq + 1) * 2 + 1, std::memory_order_release);   // a guide that used it counts as R
		}
		MarkRetired(seq);   // the lag bridge's later seal of this frame is not a second verdict
	}

	void CameraLinkCore::SetFitDoneObserver(std::function<void(uint64_t fitSeq)> f)
	{
		// Called from inside the observer it would wait for itself: the lock rule (CameraLinkCore.h) forbids it.
		assert(m_observerThread.load() != std::this_thread::get_id());
		std::lock_guard<std::mutex> lock(m_observerMutex);
		m_fitDone = std::move(f);
	}

	bool CameraLinkCore::SubmitField(std::shared_ptr<const FieldCopy> field, const FramePhaseFacts& f)
	{
		(void)f;
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		if (!worker || !field)
			return false;
		// F2 provenance: the GUIDED live matcher field is never fitted (the fit would re-measure its own guide). Seed, Ahead (the
		// producer's unguided NVOF pair, AheadFlow.h) and Synthetic are accepted.
		if (field->origin == FieldOrigin::Live)
		{
			m_counters.guidedRefused.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		CameraFitJob job;
		job.seq = field->seq;
		job.field = field;
		job.stamp = field->stamp;
		PairDescription d;
		if (m_provider)
		{
			if (!m_provider(*field, d))
			{
				m_counters.readbackDropped.fetch_add(1, std::memory_order_relaxed);
				if (m_producer)
					m_producer->NoteReset();
				return false;
			}
		}
		job.facts = d.facts;
		job.uniqueFramesBetween = d.uniqueFramesBetween;
		job.haveTimestamps = d.haveTimestamps;
		job.tsFrom = d.tsFrom;
		job.tsTo = d.tsTo;
		// Decision (overrides doc 56 1.4 deadline row): the Fitter gets NO deadline. Every pair is fully fitted, so the history is
		// deterministic; lateness is judged only at the publish / seal.
		job.facts.deadlineMicros = 0;
		if (!worker->Submit(job))
			return false;
		if (job.seq > m_lastSubmittedSeq)
			m_lastSubmittedSeq = job.seq;
		m_activeResyncGen.store(GenerationsOf(job.stamp), std::memory_order_release);
		return true;
	}

	void CameraLinkCore::OnFrameStart(const FramePhaseFacts& f)
	{
		if (!m_active || !m_pool)
			return;
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		if (worker && worker->Rebind())   // the lane was rebuilt: take the new lease (and size the seal marks)
			OnLaneRebound();
		// GEM-127 AMEND-2: the vectors-valid epoch (IVectorEngine::FieldEra: a seek / resync / gap restarted the numbering) is judged FIRST,
		// before any seal, so the old era's on-time / retired marks never judge the first frame of the new numbering.
		if (m_engine)
		{
			const uint64_t era = m_engine->FieldEra();
			if (era != m_lastEra)
			{
				const bool renumber = m_lastEra != 0;   // the first era seen is the start, not a reset
				m_lastEra = era;
				m_lastRequestedField = 0;
				m_lastSubmittedSeq = 0;
				m_activeResyncGen.store(0, std::memory_order_release);
				m_requestedAt.clear();
				m_aheadNext = 0;          // AHEAD FIT: restarts after the new numbering's newest field
				m_seedPending.clear();
				// The numbering restarted: nothing was asked, published on time or sealed in it yet. A reused seq must not read the old
				// era's marks (a stale "rejected" verdict would count a new pair as Stale / R; a stale on-time mark would pass cause b),
				// the bridge's retired marks included, and the worker's render position and parked results belong to the old numbering.
				ClearAheadMarks();
				if (m_ring)
					m_ring->Clear();   // POD1-H5: transition in-flight native slots to Draining on renumber/reset
				if (worker)
					worker->ResetRenderPosition(0);
				if (renumber)
				{
					if (m_pool)
						m_pool->Clear();
					if (!m_sealedMark.empty())
						m_sealedMark.assign(m_sealedMark.size(), ~uint64_t(0));
					if (m_producer)
						m_producer->NoteReset();
					if (m_smoother)
						m_smoother->Reset();
					m_counters.epochResets.fetch_add(1, std::memory_order_relaxed);
				}
			}
		}
		if (m_smootherResetPending.exchange(false, std::memory_order_acq_rel))
		{
			if (m_smoother)
				m_smoother->Reset();
		}
		const bool ahead = AheadActive();
		m_renderSeq = f.renderSeq != 0 ? f.renderSeq : f.seq;
		// (0) AHEAD FIT: the on-time seal of the frame starting now (its P7 was published into the on-time target before the seal).
		if (ahead)
		{
			const bool usable = m_onTimeSource && m_onTimeSource().table != nullptr;
			{
				std::lock_guard<std::mutex> lock(m_statusMutex);
				m_onTimeUsable = usable;
			}
			OnTimeSeal(m_renderSeq);
		}
		// (1) seal observer (the lag bridge's seal of f.seq; a frame the on-time seal already decided is skipped)
		if (!(ahead && Retired(f.seq)))
		{
			std::shared_ptr<const CameraModel::CameraMotion> rec;
			if (f.p7SealedPublished)
			{
				PoolEntry e;
				if (m_pool->Get(f.seq, e, /*includeUncommitted=*/true))   // GEM-128: the seal accepted a Published slot; the worker may not have Committed yet
					rec = e.record;
			}
			const bool accepted = m_sealToStore.OnSealed(f.seq, rec);
			if (accepted && !m_sealedMark.empty())
				m_sealedMark[f.seq % m_sealedMark.size()] = f.seq;
			(accepted ? m_counters.sealedOk : m_counters.sealedLate).fetch_add(1, std::memory_order_relaxed);
			if (m_settings.laneDepthZero)
				m_counters.depth0.fetch_add(1, std::memory_order_relaxed);
			// P7 lateness = the seal had no published P7 for this frame (independent of the store acceptance).
			if (!f.p7SealedPublished)
				m_events.fetch_or(1u << kEvLate, std::memory_order_relaxed);
		}
		// Measured time since the previous frame start (the output period when the host supplies it).
		const auto now = std::chrono::steady_clock::now();
		double dt = f.displayPeriodSeconds;
		if (!(dt > 0) && m_haveFrameAt)
			dt = std::chrono::duration<double>(now - m_lastFrameAt).count();
		m_lastFrameAt = now;
		m_haveFrameAt = true;
		// (2) frame-boundary ring maintenance + poll the ring, (3) request the copy of each new verified field
		if (m_ring)
			m_ring->OnFrameStart();   // POD1-H5: drain parked/draining slots at frame boundary
		OnPostSubmitGap();
		if (m_ring && m_engine)
		{
			const uint64_t latest = m_engine->LatestVerifiedFieldSeq();
			uint64_t from = m_lastRequestedField + 1;
			if (latest > m_lastRequestedField && latest - m_lastRequestedField > kMaxFieldsPerPump)
			{
				from = latest - kMaxFieldsPerPump + 1;
				if (m_lastRequestedField > 0 && from > m_lastRequestedField + 1 && m_producer)
					m_producer->NoteReset();
			}
			for (uint64_t s = from; s <= latest && latest != 0; ++s)
			{
				// AHEAD FIT: a frame the ahead fit already took needs no seed readback.
				if (ahead && m_aheadNext != 0 && s < m_aheadNext)
					continue;
				// F2: the fit reads the optical-flow SEED only (never FieldOf, the guided live field).
				VpMotion::SeedField vf;
				// P-NVOF-SPLIT: the bridge reads the camera stream's seed only (CameraSeedFieldOf: the camera pair's flow through the same
				// conversion as the shared seed); a frame with no camera seed is counted as an absent seed, never the shared hinted seed.
				if (!m_engine->CameraSeedFieldOf(s, vf) || !vf.fwd)
				{
					if (s == latest)
						m_counters.seedAbsent.fetch_add(1, std::memory_order_relaxed);   // the engine has the pair but no seed
					if (ahead && m_aheadNext != 0 && s >= m_aheadNext)
						m_aheadNext = s + 1;   // nothing to fit for s (a cadence repeat): the ahead fit goes on after it
					continue;   // no seed for this seq (a cadence repeat, or no seed: the camera_fit fallback): not a drop
				}
				bool seedFallback = false;
				if (ahead)
				{
					SetAheadConsistency(vf.consistencyPx);   // the matcher's own limit, as the ahead trust judges it
					if (m_aheadNext != 0 && s >= m_aheadNext)
					{
						// The render reached s without an ahead pair (low latency, a producer drop, a pair not computed in time): the seed
						// takes s (the bridge path), visibly; later ahead pairs wait until its fit is submitted (fit order).
						m_counters.aheadNoPair.fetch_add(1, std::memory_order_relaxed);
						m_aheadNext = s + 1;
						m_events.fetch_or(1u << kEvAhead, std::memory_order_relaxed);
						seedFallback = true;
					}
				}
				if (seedFallback && m_ring->Request(vf))
					m_seedPending.push_back(s);   // the copy is on the way: the ahead submissions wait for its fit
				else if (seedFallback)
				{
					m_counters.readbackDropped.fetch_add(1, std::memory_order_relaxed);
					m_events.fetch_or(1u << kEvReadback, std::memory_order_relaxed);
					if (m_producer)
						m_producer->NoteReset();   // a hole in the pair chain
					continue;
				}
				if (!seedFallback && !m_ring->Request(vf))
				{
					m_counters.readbackDropped.fetch_add(1, std::memory_order_relaxed);
						m_events.fetch_or(1u << kEvReadback, std::memory_order_relaxed);
					if (m_producer)
						m_producer->NoteReset();   // a hole in the pair chain
				}
				else
				{
					if (m_requestedAt.size() >= 64)
						m_requestedAt.erase(m_requestedAt.begin());   // bounded: a copy that never came back is not timed
					m_requestedAt[vf.seq] = now;
				}
			}
			if (latest > m_lastRequestedField)
				m_lastRequestedField = latest;
			// POD1-H5: submit queued native readbacks immediately (1 batched pl_gpu_flush instead of stalling until next Poll()).
			m_ring->FlushPending();
		}
		if (ahead)
		{
			// AHEAD FIT: a seed fallback copy that never came back (a dropped readback) does not hold the ahead fit for ever.
			for (auto it = m_seedPending.begin(); it != m_seedPending.end();)
			{
				if (*it + kSeedPendingFrames < m_renderSeq)
				{
					if (m_producer)
						m_producer->NoteReset();
					it = m_seedPending.erase(it);
				}
				else
				{
					++it;
				}
			}
			PollAhead();
			if (worker)
				worker->Tick(m_renderSeq);   // the parked results see the new render position (the bridge's markers of it exist now)
		}
		if (m_settings.deterministic && worker)
			worker->ProcessQueued();
		// Queue-full drops since the last frame.
		const uint64_t qf = m_counters.queueFull.load(std::memory_order_relaxed);
		if (qf != m_seenQueueFull)
		{
			m_seenQueueFull = qf;
			m_events.fetch_or(1u << kEvQueue, std::memory_order_relaxed);
		}
		// Holds: an event engages for kHoldSeconds of measured time; no event lets the time run down.
		const uint32_t ev = m_events.exchange(0, std::memory_order_relaxed);
		std::lock_guard<std::mutex> lock(m_statusMutex);
		for (int i = 0; i < kEvCount; ++i)
		{
			Hold& h = m_hold[i];
			if ((ev >> i) & 1u)
				h.remaining = kHoldSeconds;
			else
				h.remaining -= dt > 0 ? dt : 0;
			h.engaged = h.remaining > 0;
		}
		m_facts.lateNow = m_hold[kEvLate].engaged;
		m_facts.readbackFailedNow = m_hold[kEvReadback].engaged;
		m_facts.timingUnknownNow = m_hold[kEvTiming].engaged;
		m_facts.slipNow = m_hold[kEvSlip].engaged;
		m_facts.queueFullNow = m_hold[kEvQueue].engaged;
	}

	void CameraLinkCore::OnPostSubmitGap()
	{
		if (!m_active)
			return;
		if (m_ring)
		{
			std::vector<std::shared_ptr<FieldCopy>> ready;
			const uint64_t failedBefore = m_ring->Stats().failed;
			m_ring->Poll(ready);
			const uint64_t failedNow = m_ring->Stats().failed;
			if (failedNow > failedBefore)
			{
				// A copy that reported an error (not "still drawing") was freed: shown like a failed request.
				m_counters.readbackDropped.fetch_add(failedNow - failedBefore, std::memory_order_relaxed);
				m_events.fetch_or(1u << kEvReadback, std::memory_order_relaxed);
				if (m_producer)
					m_producer->NoteReset();   // a hole in the pair chain
			}
			FramePhaseFacts none;
			SubmitReady(ready, none);
		}
		if (AheadActive())
		{
			// AHEAD FIT: after the render the on-time target's inputs of the next frame exist (the skeleton feeds them at AfterRender):
			// the parked results try again, and pairs the producer finished meanwhile are taken.
			PollAhead();
			if (const std::shared_ptr<CameraFitWorker> worker = WorkerShared())
				worker->Tick(m_renderSeq);
		}
	}

	size_t CameraLinkCore::ProcessPending()
	{
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		return worker ? worker->ProcessQueued() : 0;
	}

	uint64_t CameraLinkCore::ReadbackFlushCount() const
	{
		return m_ring ? m_ring->FlushCount() : 0;
	}

	bool CameraLinkCore::ReadbackHasPendingFlush() const
	{
		return m_ring && m_ring->HasPendingFlush();
	}

	void CameraLinkCore::OnResult(const CameraFitJob& job, const CameraFitResult& r, PublishOutcome o)
	{
		const CameraModel::CameraMotion* rec = r.record.get();
		{
			std::lock_guard<std::mutex> lock(m_statusMutex);
			++m_records;
			if (rec)
			{
				m_ambiguousRecords += rec->reason == CameraModel::Reason::Ambiguous ? 1u : 0u;
				m_facts.ambiguousNow = m_ambiguous.Observe(rec->reason, rec->pairSeconds);
				m_facts.ambiguousShare = m_records ? double(m_ambiguousRecords) / double(m_records) : 0.0;
				m_lastFit.have = true;
				m_lastFit.type = rec->params.type;
				m_lastFit.confidence = rec->confidence;
				m_lastFit.fitMs = double(rec->costMicros) / 1000.0;
				m_lastFit.reason = rec->reason;
				m_lastFit.verdictFlags = rec->verdictFlags;
				m_lastFit.published = IsPublished(o);
			}
			if (r.timingUnknown)
				m_events.fetch_or(1u << kEvTiming, std::memory_order_relaxed);
			if (r.status == AssembleStatus::NotFittedSlip || r.status == AssembleStatus::NotFittedAncient)
				m_events.fetch_or(1u << kEvSlip, std::memory_order_relaxed);
		}
		if (r.record && m_smoother && IsPublished(o) && !m_smootherResetPending.load(std::memory_order_acquire))
		{
			const uint64_t activeGen = m_activeResyncGen.load(std::memory_order_acquire);
			if (activeGen == 0 || GenerationsOf(job.stamp) == activeGen)
				m_smoother->Push(r.record);
		}
		if (job.ahead)
		{
			// AHEAD FIT: where the result went. On time: the render thread's on-time seal reads the mark at the frame's Begin.
			if (o == PublishOutcome::PublishedOnTime)
				m_onTimeMark[job.seq % kAheadMarks].store(job.seq + 1, std::memory_order_release);
			else
				m_events.fetch_or(1u << kEvAhead, std::memory_order_relaxed);   // bridged or late: the frame missed the on-time seal
		}
		{
			std::shared_ptr<CameraDump> dump;
			{
				std::lock_guard<std::mutex> lock(m_dumpMutex);
				dump = m_dump;
			}
			if (dump)
				dump->Offer(job.field, r.record);   // after Fit: a bounded push that drops visibly, never a wait
		}
		if (rec && rec->costMicros > 0)
		{
			PassTimers::Inbox::Motion().PostCameraFit(static_cast<double>(rec->costMicros) * 1e-3);   // camera.fit: CPU work (the worker)
		}
		{
			std::lock_guard<std::mutex> lock(m_traceMutex);
			if (m_trace.is_open() && rec)
			{
				char b[512];
				std::snprintf(b, sizeof(b), "%llu,%llu,%llu,%.9g,%s,%.6g,%d,%.9g/%.9g/%.9g/%.9g/%.9g/%.9g/%.9g/%.9g/%.9g,%lld,%d,%d\n",
					(unsigned long long)job.seq, (unsigned long long)rec->pairFrom, (unsigned long long)rec->pairTo, rec->pairSeconds,
					CameraModel::ReasonTextOf(rec->reason, rec->verdictFlags), rec->confidence, int(rec->params.type),
					rec->params.h[0], rec->params.h[1], rec->params.h[2], rec->params.h[3], rec->params.h[4], rec->params.h[5],
					rec->params.h[6], rec->params.h[7], rec->params.h[8],
					(long long)rec->costMicros, IsPublished(o) ? 0 : 1, IsPublished(o) ? 1 : 0);
				m_trace << b;
			}
		}
		// K4: the guide lane job. After the publish, outside the status / trace locks. The observer mutex is held for the call, so
		// SetFitDoneObserver(nullptr) (the adapter's Detach) returns only when no call is in flight: the observer's captures stay valid.
		std::lock_guard<std::mutex> lock(m_observerMutex);
		if (m_fitDone)
		{
			m_observerThread.store(std::this_thread::get_id());
			m_fitDone(job.seq);
			m_observerThread.store(std::thread::id());
		}
	}

	void CameraLinkCore::SetDump(std::shared_ptr<CameraDump> dump)
	{
		std::lock_guard<std::mutex> lock(m_dumpMutex);
		m_dump = std::move(dump);
	}

	LastFitSummary CameraLinkCore::LastFit() const
	{
		std::lock_guard<std::mutex> lock(m_statusMutex);
		return m_lastFit;
	}

	std::vector<FallbackCatalog::Decision> CameraLinkCore::CollectDecisions()
	{
		StatusFacts f;
		bool usable = false;
		{
			std::lock_guard<std::mutex> lock(m_statusMutex);
			f = m_facts;
			usable = m_onTimeUsable;
		}
		std::vector<FallbackCatalog::Decision> d = BuildDecisions(f);
		// Non-destructive hold window reusing EarlyUploadRenderUploads default windowMs = 2000 ms (Rule 1).
		// Safe under concurrent callers (GUI / status / render threads) — zero delta stealing!
		const uint64_t lateMs = m_counters.photoLastSkippedLateMs.load(std::memory_order_acquire);
		const uint64_t nowMs = FitCounters::SteadyNowMs();
		const bool lateRecent = lateMs != 0 && (nowMs >= lateMs) && (nowMs - lateMs) < FallbackCatalog::EarlyUploadRenderUploads::kDefaultWindowMs;
		for (FallbackCatalog::Decision p : PhotometricDecisions(m_counters, f.graphHasP7))
		{
			if (p.id == kIdPhotometricGpuLate && !lateRecent)
				p = FallbackCatalog::Released(kIdPhotometricGpuLate);
			d.push_back(p);
		}
		if (m_settings.aheadFit && !m_settings.deterministic && f.graphHasP7)
		{
			// AHEAD FIT (only when it is on): no usable on-time target = every frame bridged, a visible downgrade. A late frame with a target
			// is informational only (AheadLateLine in the status lines), never engaged here.
			const std::string why = "camera: ahead fit has no on-time seal target (" + std::string(kAheadNoTargetText) + ")";
			d.push_back(!usable ? FallbackCatalog::Engaged(kIdAheadNoTarget, why) : FallbackCatalog::Released(kIdAheadNoTarget));
		}
		if (m_settings.p9Wanted && m_smoother)
			d.push_back(SmootherDecision(m_smoother->EffectiveLead(), f.graphHasP7));
		return d;
	}

	void CameraLinkCore::CollectStatus(std::vector<std::string>& lines)
	{
		if (!m_active)
			return;
		lines.push_back(StatusLine(m_counters));
		lines.push_back(PhotometricStatusLine(m_counters));
		if (const std::shared_ptr<CameraFitWorker> worker = WorkerShared())
			if (!m_settings.deterministic)
		{
			// H2: where the R3 GPU form runs, and how often it was later than the pair period (skipped, the vector model stood).
			const std::string adapter = worker->PhotoGpuAdapter();
			lines.push_back("camera photometric refine GPU: " + (adapter.empty() ? std::string("not made yet (no luma pair yet)") : adapter)
				+ "; " + std::to_string(m_counters.photoSkippedLate.load()) + " pairs skipped late (the GPU had not answered within the pair period)");
		}
		if (m_producer)
		{
			// H3 / R-L3: the fitter refinements the RUNNING fitter has on (built at the lane attach), and a note when the settings differ.
			const CameraModel::Config& want = m_settings.fit;
			const CameraModel::Config& fc = m_producer->FitConfig();
			std::string refinements = FitRefinementsLine(fc.waterBlockExclude, fc.dynTexture, fc.staticCamera);
			const bool pending = fc.waterBlockExclude != want.waterBlockExclude || fc.dynTexture != want.dynTexture || fc.staticCamera != want.staticCamera;
			if (pending)
				refinements += std::string(refinements.empty() ? "camera fit refinements:" : ";")
					+ " changed camera_fit_* settings apply when the camera lane is next rebuilt";
			if (!refinements.empty())
				lines.push_back(refinements);
		}
		if (m_settings.p9Wanted && m_smoother)
			lines.push_back(m_smoother->StatusLine());
		if (m_settings.aheadFit)
		{
			lines.push_back(m_settings.deterministic ? std::string(kAheadDeterministicText)
				: AheadStatusLine(m_counters, OnTimeUsable() ? m_onTimeName : std::string(kAheadNoTargetText)));
			if (!m_settings.deterministic)
				lines.push_back(AheadLateLine(m_counters));   // G-A2: informational
		}
		for (const FallbackCatalog::Decision& d : CollectDecisions())
			if (d.engaged)
				lines.push_back(d.reason);
		lines.push_back("camera: text guard: none (no producer yet)");
		if (m_producer)
		{
			const PairTiming& t = m_producer->Timing();
			lines.push_back(std::string("camera: pair timing from ") + Text(t.Basis()));
		}
	}

	std::shared_ptr<const CameraModel::CameraMotion> CameraLinkCore::SealedRecord(uint64_t seq) const
	{
		if (!m_pool || m_sealedMark.empty() || m_sealedMark[seq % m_sealedMark.size()] != seq)
			return nullptr;
		PoolEntry e;
		if (!m_pool->Get(seq, e))
			return nullptr;
		if (P2Stale(e))
		{
			m_counters.p2RefusedUse.fetch_add(1, std::memory_order_relaxed);   // G-A3 at the consumer read
			return nullptr;
		}
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		if (e.haveHonoured && worker)
		{
			// AHEAD FIT re-check at consumption: the stamp honoured at the publish must still be the frame's stamp in the Indicator of the
			// lane it was published into (a resync after the publish rejects the record here too; counted, shown in the ahead status line).
			const VpSkeleton::LaneLease l = e.onTime && m_onTimeSource ? m_onTimeSource() : worker->Lease();
			if (l.indicator)
			{
				const VpIndicator::Stamp cur = l.indicator->StampOf(seq);
				if (l.indicator->HandedOver() || !VpIndicator::SameFor(e.honoured, cur, kP7StampMask))
				{
					m_counters.staleAtUse.fetch_add(1, std::memory_order_relaxed);
					return nullptr;
				}
			}
		}
		return e.record;
	}

	bool CameraLinkCore::ReadOwnP7Slot(uint64_t seq, P7SlotRead& r, bool withBlocks) const
	{
		// The slot the owner published into: the on-time target first (an on-time record is there), then its own lag-bridge lane.
		if (m_onTimeSource && ReadP7Slot(m_onTimeSource(), seq, r, withBlocks))
			return true;
		const std::shared_ptr<CameraFitWorker> worker = WorkerShared();
		return worker && ReadP7Slot(worker->Lease(), seq, r, withBlocks);
	}

	std::shared_ptr<const CameraModel::CameraMotion> CameraLinkCore::OnTimeRecord(uint64_t seq, OnTimeCheck check, OnTimeMiss& why) const
	{
		// K4 at d = 0 (refs 93-prep-cam-d0 section 1): SealedRecord's checks without the sealed mark (the matcher of N runs before N's seal).
		// The decision is CameraLink::OnTimeVerdictOfSlot, the one rule every consumer applies to the P7 slot; this owner call adds only what the
		// slot cannot say (the seal verdict, the P2 epoch source, the causes of an absent slot) and returns the pool's record.
		why = OnTimeMiss::None;
		if (!m_pool)
		{
			why = OnTimeMiss::Bridged;   // no camera fit at all: structural (shown as "no on-time target")
			return nullptr;
		}
		const bool rejectedAtSeal = m_sealVerdict[seq % kAheadMarks].load(std::memory_order_acquire) == (seq + 1) * 2 + 1;
		P7SlotRead r;
		if (!ReadOwnP7Slot(seq, r))
		{
			// Nothing published. The seal rejected it: stale. Its ahead copy was asked for: not published in time.
			if (rejectedAtSeal)
				why = OnTimeMiss::Stale;
			else
				why = m_aheadAsked[seq % kAheadMarks].load(std::memory_order_acquire) == seq + 1 ? OnTimeMiss::NotPublished : OnTimeMiss::NoAheadPair;
			return nullptr;
		}
		r.rejected = rejectedAtSeal;
		uint64_t p2Now = 0;
		const bool haveP2Now = P2EpochNow(p2Now);
		why = OnTimeVerdictOfSlot(r, seq, check, p2Now, haveP2Now);
		if (why != OnTimeMiss::None)
			return nullptr;
		PoolEntry e;
		if (!m_pool->Get(seq, e))
		{
			why = OnTimeMiss::NotPublished;   // the slot is published, the owner's pool entry is not committed yet (Commit follows the Publish)
			return nullptr;
		}
		return e.record;
	}

	bool CameraLinkCore::P2EpochNow(uint64_t& epoch) const
	{
		epoch = m_p2Epoch ? m_p2Epoch() : 0;
		return static_cast<bool>(m_p2Epoch);
	}

	bool ReadP7Slot(const VpSkeleton::LaneLease& lease, uint64_t seq, P7SlotRead& out, bool withBlocks, bool withHash)
	{
		out = P7SlotRead();
		if (!lease.table || !lease.bytes)
			return false;
		const VpSkeleton::SlotSet* set = lease.table->Find(VpSkeleton::kP7CameraFit);
		if (!set)
			return false;
		// A seqlock on the slot word (AnalysisLane.h ReadPublishedBytes' shape, keeping the honoured stamp it snapshots): the slot must name the
		// same ring slot of the same claim before and after the copy, or the lane recycled it during the read.
		const VpSkeleton::PublishedSlotView v0 = set->PublishedViewOf(seq);
		if (!v0.present || !VpSkeleton::UsesLaneHeader(v0.state) || v0.index < 0 || static_cast<uint16_t>(v0.index) >= set->Ring())
		{
			const VpSkeleton::SlotState st = set->StateOf(seq);
			out.rejected = st == VpSkeleton::SlotState::Rejected || st == VpSkeleton::SlotState::RejectedLaneOwned;
			return false;
		}
		const uint8_t* raw = lease.bytes->Ring(static_cast<size_t>(v0.index));
		CameraModel::CameraMotion rec;
		size_t used = 0;
		const bool decoded = raw && DecodeRecordPod(raw, lease.bytes->Bytes(), rec, withBlocks, &used);
		const uint64_t hash = decoded && withHash ? Fnv1a64(raw, used) : 0;
		std::atomic_thread_fence(std::memory_order_acquire);
		const VpSkeleton::PublishedSlotView v1 = set->PublishedViewOf(seq);
		if (!decoded || !v1.present || !VpSkeleton::UsesLaneHeader(v1.state) || v1.index != v0.index || v1.seq != seq || v1.gen != v0.gen ||
			v1.cgen != v0.cgen)
			return false;
		out.present = true;
		out.sealedAccepted = v0.state == VpSkeleton::SlotState::Sealed;
		bool stampHonoured = true;
		if (lease.indicator != nullptr)
		{
			const VpIndicator::Stamp cur = lease.indicator->StampOf(seq);
			stampHonoured = !lease.indicator->HandedOver() && VpIndicator::SameFor(v0.honoured, cur, kP7StampMask);
		}
		out.stampHonoured = stampHonoured;
		out.rec = std::move(rec);
		out.id.seq = seq;
		out.id.honoured = v0.honoured;
		out.id.contentHash = hash;
		return true;
	}

	SealVerdict CameraLinkCore::OnTimeSealVerdict(uint64_t seq) const
	{
		const uint64_t v = m_sealVerdict[seq % kAheadMarks].load(std::memory_order_acquire);
		if (v / 2 != seq + 1)
			return SealVerdict::Pending;
		return (v & 1u) != 0 ? SealVerdict::Rejected : SealVerdict::Accepted;
	}

	std::shared_ptr<const CameraModel::CameraMotion> CameraLinkCore::CausalRecord(uint64_t seq) const
	{
		PoolEntry e;
		return m_pool && m_pool->Get(seq, e) ? e.record : nullptr;
	}

	void CameraLinkCore::UpdateP9Lead(int laneLead)
	{
		m_settings.p9LaneLead = laneLead;
		if (m_smoother)
			m_smoother->SetLaneLead(m_settings.laneDepthZero ? 0 : laneLead);
	}

	std::shared_ptr<const CameraModel::CameraMotion> CameraLinkCore::SmoothedRecord(uint64_t seq, bool* smoothedOut) const
	{
		if (smoothedOut)
			*smoothedOut = false;
		if (m_smoother)
		{
			SmoothQueryResult q;
			if (m_smoother->Query(seq, q) && q.record)
			{
				if (smoothedOut)
					*smoothedOut = q.smoothed;
				return q.record;
			}
		}
		// No smoothed record: the causal P7 record, read from the P7 slot (scalars only: the dejudder reads params / picture / verdict), not the pool.
		P7SlotRead r;
		if (!ReadOwnP7Slot(seq, r, /*withBlocks=*/false))
			return nullptr;
		return std::make_shared<const CameraModel::CameraMotion>(std::move(r.rec));
	}

	bool CameraLinkCore::FitEntryOf(uint64_t seq, std::shared_ptr<const CameraModel::CameraMotion>& rec) const
	{
		rec.reset();
		PoolEntry e;
		// GEM-128: the callers (the P8 fill, live and lane) ask only for a frame whose P7 slot is Published or Sealed, i.e. after the worker's
		// Publish; its Commit follows a moment later, so the uncommitted entry is read too (the same rule as the seal observer).
		if (!m_pool || !m_pool->Get(seq, e, /*includeUncommitted=*/true))
			return false;
		rec = e.record;
		return true;
	}

	bool CameraLinkCore::LabelsFor(uint64_t seq, CameraConsumer c, CameraLabelsView& out)
	{
		out = CameraLabelsView();
		return labelsProvider ? labelsProvider(seq, c, out) : false;
	}

	std::shared_ptr<const CameraModel::GuidanceFrame> CameraLinkCore::GuideFor(uint64_t seq)
	{
		return guideProvider ? guideProvider(seq) : nullptr;
	}

	bool DecodeRecordPod(const uint8_t* in, size_t bytes, CameraModel::CameraMotion& m, bool withBlocks, size_t* usedBytes)
	{
		if (!in || bytes == 0)
			return false;
		detail::Reader r(in, bytes);
		const uint32_t magic = r.Get<uint32_t>();
		if (!r.ok || (magic != kRecordPodMagic && magic != kRecordPodMagicV3 && magic != kRecordPodMagicV2 && magic != kRecordPodMagicV1))
			return false;
		const bool crd4 = magic == kRecordPodMagic;
		const bool crd3Up = crd4 || magic == kRecordPodMagicV3;
		CameraModel::CameraMotion x;
		x.seq = r.Get<uint64_t>(); x.pairFrom = r.Get<uint64_t>(); x.pairTo = r.Get<uint64_t>(); x.pairSeconds = r.Get<double>();
		x.resyncGeneration = r.Get<uint64_t>(); x.rebaseGeneration = r.Get<uint64_t>();
		x.valid = r.Get<uint8_t>() != 0;
		const uint8_t type = r.Get<uint8_t>();
		const uint8_t reason = r.Get<uint8_t>();
		if (type > kRecordPodLastModelType || reason > kRecordPodLastReason)
			return false;
		x.params.type = static_cast<CameraModel::ModelType>(type);
		x.reason = static_cast<CameraModel::Reason>(reason);
		const uint8_t flags = r.Get<uint8_t>();
		x.seededFromNext = (flags & 1) != 0; x.bridged = (flags & 2) != 0; x.inFade = (flags & 4) != 0;
		x.smoothed = (flags & 8) != 0; x.labelsOnGpu = (flags & 16) != 0;
		for (int i = 0; i < 9; ++i) x.params.h[i] = r.Get<double>();
		const uint8_t smoothedType = r.Get<uint8_t>();
		if (smoothedType > kRecordPodLastModelType)
			return false;
		x.smoothedParams.type = static_cast<CameraModel::ModelType>(smoothedType);
		for (int i = 0; i < 9; ++i) x.smoothedParams.h[i] = r.Get<double>();
		x.rates.logScale = r.Get<double>(); x.rates.angle = r.Get<double>(); x.rates.tx = r.Get<double>(); x.rates.ty = r.Get<double>();
		x.confidence = r.Get<double>();
		CameraModel::Signals& s = x.signals;
		s.inlierShare = r.Get<double>(); s.precision = r.Get<double>(); s.coverage = r.Get<double>(); s.temporal = r.Get<double>();
		s.conditioning = r.Get<double>(); s.engineAgreement = r.Get<double>(); s.inverse = r.Get<double>();
		s.ambiguity = r.Get<double>(); s.logit = r.Get<double>();
		const uint8_t sf = r.Get<uint8_t>();
		s.haveBackward = (sf & 1) != 0; s.haveEngine = (sf & 2) != 0;
		detail::GetFadeFields(r, x);
		x.samples = r.Get<uint32_t>(); x.hypotheses = r.Get<uint32_t>(); x.costMicros = r.Get<int64_t>();
		x.picture.left = r.Get<int32_t>(); x.picture.top = r.Get<int32_t>(); x.picture.right = r.Get<int32_t>(); x.picture.bottom = r.Get<int32_t>();
		const uint32_t objectCount = r.Get<uint32_t>();
		if (crd3Up || magic == kRecordPodMagicV2)
		{
			x.verdictFlags = r.Get<uint8_t>();
			x.layerFlags = r.Get<uint8_t>();
			x.finalRefineCells = r.Get<uint32_t>();
			s.dynShare = r.Get<double>(); s.dynTemporal = r.Get<double>(); s.dynSpatial = r.Get<double>(); s.dynField = r.Get<double>();
			s.waterExcludedShare = r.Get<double>();
			s.staticRing = r.Get<double>(); s.staticFit = r.Get<double>();
			s.border = r.Get<double>(); s.continuity = r.Get<double>();
			x.layerRisk = r.Get<double>();
			x.haveObjectLayer = r.Get<uint8_t>() != 0;
			x.objectLayer.id = r.Get<uint8_t>();
			const uint8_t objType = r.Get<uint8_t>();
			if (objType > kRecordPodLastModelType)
				return false;
			x.objectLayer.type = static_cast<CameraModel::ModelType>(objType);
			for (int i = 0; i < 9; ++i) x.objectLayer.h[i] = r.Get<double>();
			x.objectLayer.blocks = r.Get<uint32_t>();
			x.objectLayer.cx = r.Get<double>(); x.objectLayer.cy = r.Get<double>();
			s.dynCurvature = r.Get<double>(); s.dynRhoTemp = r.Get<double>();
			s.rawShare = r.Get<double>(); s.shearEnergy = r.Get<double>(); s.dipoleTB = r.Get<double>(); s.dipoleLR = r.Get<double>();
			x.absThresholdPx = r.Get<double>();
		}
		if (crd3Up)
		{
			x.blockGridW = r.Get<int32_t>();
			x.blockGridH = r.Get<int32_t>();
			if (x.blockGridW < 0 || x.blockGridH < 0)
				return false;
		}
		if (crd4)
		{
			x.onTimeFlags = r.Get<uint8_t>();
			x.p2Epoch = r.Get<uint64_t>();
			// The block section: header, the arrays present, the objects. Every length is checked against the bytes that are left BEFORE
			// anything is allocated, so a corrupt grid never allocates or reads past the buffer.
			const int32_t gridW = r.Get<int32_t>();
			const int32_t gridH = r.Get<int32_t>();
			const double blockSize = r.Get<double>();
			const float absThr = r.Get<float>();
			const float relThr = r.Get<float>();
			const uint8_t mask = r.Get<uint8_t>();
			if (!r.ok || gridW < 0 || gridH < 0 || objectCount > 255u)
				return false;
			const size_t cells = static_cast<size_t>(gridW) * static_cast<size_t>(gridH);
			if (cells == 0 && mask != 0)
				return false;
			if (cells > r.Left() || cells * BlockCellBytes(mask) + static_cast<size_t>(objectCount) * kObjectPodBytes > r.Left())
				return false;
			if (cells != 0 && withBlocks)
			{
				auto bd = std::make_shared<CameraModel::BlockData>();
				bd->gridW = gridW;
				bd->gridH = gridH;
				bd->blockSize = blockSize;
				bd->absThresholdPx = absThr;
				bd->relThreshold = relThr;
				if (mask & kBlockArrayLabel)
				{
					bd->label.resize(cells);
					r.Raw(bd->label.data(), cells);
				}
				if (mask & kBlockArrayResX)
				{
					bd->resX.resize(cells);
					r.Raw(bd->resX.data(), cells * sizeof(float));
				}
				if (mask & kBlockArrayResY)
				{
					bd->resY.resize(cells);
					r.Raw(bd->resY.data(), cells * sizeof(float));
				}
				if (mask & kBlockArrayModelX)
				{
					bd->modelX.resize(cells);
					r.Raw(bd->modelX.data(), cells * sizeof(float));
				}
				if (mask & kBlockArrayModelY)
				{
					bd->modelY.resize(cells);
					r.Raw(bd->modelY.data(), cells * sizeof(float));
				}
				if (mask & kBlockArrayObjectId)
				{
					bd->objectId.resize(cells);
					r.Raw(bd->objectId.data(), cells);
				}
				if (mask & kBlockArrayTinyMover)
				{
					bd->tinyMover.resize(cells);
					r.Raw(bd->tinyMover.data(), cells);
				}
				if (mask & kBlockArrayExcluded)
				{
					bd->excluded.resize(cells);
					r.Raw(bd->excluded.data(), cells);
				}
				x.blocks = std::move(bd);
			}
			else
				r.n += cells * BlockCellBytes(mask);   // skipped: the arrays are not wanted (or there are none)
			for (uint32_t i = 0; i < objectCount; ++i)
			{
				CameraModel::ObjectModel o;
				o.id = r.Get<uint8_t>();
				const uint8_t ot = r.Get<uint8_t>();
				if (ot > kRecordPodLastModelType)
					return false;
				o.type = static_cast<CameraModel::ModelType>(ot);
				for (int k = 0; k < 9; ++k) o.h[k] = r.Get<double>();
				o.blocks = r.Get<uint32_t>();
				o.cx = r.Get<double>();
				o.cy = r.Get<double>();
				x.objects.push_back(o);
			}
		}
		if (!r.ok)
			return false;
		m = x;
		if (usedBytes)
			*usedBytes = r.n;
		return true;
	}
}
