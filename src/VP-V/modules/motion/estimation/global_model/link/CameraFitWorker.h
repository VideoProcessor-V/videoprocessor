// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera link (K1-5): the interim driver of the P7 producer until SK-W makes the lane runner live (K1-9 replaces it by a
// LaneRunner registration of the same CameraFitProducer). ONE std::thread, started only when the graph contains P7, with a
// bounded job queue (mutex + condition variable). It drives the producer through Claim -> write -> stamp -> Publish
// exactly as the lane protocol (SlotSet) requires; the render thread never waits on it:
//  * Submit() never blocks beyond the queue mutex; a full queue drops the NEWEST job, counts it and requests a fitter reset
//    (a hole in the pair chain would otherwise feed the temporal seed a non-consecutive pair): visible, never silent.
//  * Every submitted pair is FITTED, even when it turns out to be late; a late result is not published (the SlotSet
//    discards it, the pool entry is erased) so the fit history is the same with and without lateness.
// Deterministic runs call ProcessJob() directly on the calling thread (no thread started at all).
#pragma once

#include "CameraFitProducer.h"

#include <VP-V/core/LaneLease.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefineGpu.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace CameraLink
{
	// PublishedOnTime: AHEAD FIT only, the record went into the on-time target (before its frame's seal) instead of the lag bridge.
	enum class PublishOutcome : uint8_t { Published, LateClaim, LateNotWritable, LateInputs, LateSeal, NoProduct, StaleLane, PublishedOnTime, StaleP2 };
	inline bool IsPublished(PublishOutcome o) { return o == PublishOutcome::Published || o == PublishOutcome::PublishedOnTime; }

	inline const char* Text(PublishOutcome o)
	{
		switch (o)
		{
		case PublishOutcome::Published: return "published";
		case PublishOutcome::LateClaim: return "late (slot already sealed or taken)";
		case PublishOutcome::LateNotWritable: return "late (slot still pinned)";
		case PublishOutcome::LateInputs: return "late (inputs not published)";
		case PublishOutcome::LateSeal: return "late (sealed before the publish)";
		case PublishOutcome::StaleLane: return "refused (the lane graph was rebuilt after the job was submitted)";
		case PublishOutcome::PublishedOnTime: return "published on time";
		case PublishOutcome::StaleP2: return "refused (the P2 pair's vectors-valid epoch moved: a resync / gap after FlowOf)";
		default: return "no P7 product in the graph";
		}
	}

	struct CameraFitEnv
	{
		// The lane objects (SlotTable, the P7 bytes ring, the Indicator) are held through a LaneLease, never raw pointers: the lane
		// swaps them on every rebuild. `leaseSource` re-acquires the current lease (AnalysisLane::Lease bound to P7; thread-safe);
		// `lease` is the first one. Standalone / tests without a lane: lease = LaneLease::Borrow(...) and no source (never stale).
		VpSkeleton::LaneLease lease;
		VpSkeleton::LaneLeaseSource leaseSource;
		// CP-A1-D4-CAMLABEL-FIELDCOPY: the leases whose bytes ring is the declared product p7f_camera_fit_field (the product's storage), one
		// per publish target: `fieldLeaseSource` for the lag bridge (the worker's own lane), `fieldOnTimeSource` for the on-time target.
		// Empty = no field storage there: the product is not published and P8 produces no labels for that frame (visibly).
		VpSkeleton::LaneLeaseSource fieldLeaseSource;
		VpSkeleton::LaneLeaseSource fieldOnTimeSource;
		CameraRecordPool* pool = nullptr;
		FitCounters* counters = nullptr;
		// Optional overrides; unset, the lease's bytes ring (>= kRecordPodMaxBytes per slot) and Indicator::StampOf are used.
		std::function<uint8_t*(int slot)> slotBytes;                   // the P7 ring slot bytes
		std::function<VpIndicator::Stamp(uint64_t seq)> stampOf;       // Indicator::StampOf, read AFTER the pins
		size_t queueCapacity = 4;
		// Called on the fitting thread after every job (published or late): status and the trace. Must be short.
		std::function<void(const CameraFitJob&, const CameraFitResult&, PublishOutcome)> onResult;
		// AHEAD FIT (camera_ahead_fit; false = the worker runs exactly as before). A job marked `ahead` is fitted at once (in submit order,
		// so the fit history is the same whenever it is published) and its result is PARKED until it can be published:
		//   * on time: into the on-time target (onTimeSource: the lane that seals P7(N) at N), while N's seal has not run (N > the render
		//     position given to Tick); "inputs not published" there is retried at the next Tick (the target's P3 / P4 / P2 of N appear
		//     just before N's seal), any other refusal goes to the bridge;
		//   * bridged: into the lag bridge (the worker's own lease), once N has started rendering (its markers exist; N <= render position).
		// Every park ends in exactly one onResult. A full park ends its oldest entry as late. Seed jobs (not ahead) publish as before.
		bool aheadMode = false;
		VpSkeleton::LaneLeaseSource onTimeSource;   // empty = no on-time target: every ahead result is bridged (shown)
		// G-A3: the engine's CURRENT vectors-valid epoch (IVectorEngine::FieldEra, any thread); an Ahead field whose p2Epoch differs is
		// refused at the claim (PublishOutcome::StaleP2, FitCounters::p2RefusedClaim). Empty = no check.
		std::function<uint64_t()> p2Epoch;
		// AHEAD FIT (audit F3): the pair's whole-frame motion (the engine's FlowGlobal), worked out on the camera worker before the fit. Any
		// thread, pure CPU. Empty = no engine-global prior for ahead jobs.
		std::function<void(AheadCopy&)> aheadGlobal;
		size_t parkCapacity = 64;
		// CE-R3-GPU-FORM: enable lazy PhotometricRefinerGpu + RefineUploadInput strictly on the single fitting thread when a
		// job carrying luma reaches photometric refinement. False = CPU reference only (0 GPU objects created).
		bool gpuPhotometric = false;
		// Optional D3D11 compute device factory (test / caller seam: returns an AddRef'd device + immediate context owned by the
		// worker thread, or false with `why` to exercise visible Unavailable -> CPU fallback). Empty = default private D3D11 device.
		std::function<bool(ID3D11Device**, ID3D11DeviceContext**, std::string*)> gpuDeviceFactory;
		// H2 (camera audit 2026-11-28): the RENDER adapter, asked lazily on the fit thread when the R3 GPU device is first made
		// (the render GPU can arrive after the lane). Writes the adapter LUID (LowPart, HighPart) and its name; false = not known
		// yet, and then no GPU device is made (visible as "unavailable": the CPU reference runs). Never the default adapter.
		std::function<bool(uint32_t*, int32_t*, std::string*)> renderAdapter;
		// R-H2 test seam: >= 0 replaces the measured R3 GPU wait budget (seconds), also with an injected device (which otherwise waits:
		// deterministic results). -1 = the production rule (see RunGpuPhotometric).
		double gpuCollectBudgetOverrideSeconds = -1;
	};

	class CameraFitWorker
	{
	public:
		CameraFitWorker(CameraFitProducer& producer, const CameraFitEnv& env);
		~CameraFitWorker();
		CameraFitWorker(const CameraFitWorker&) = delete;
		CameraFitWorker& operator=(const CameraFitWorker&) = delete;

		// Creates the single thread. Call only when the graph contains P7. False when already running.
		bool Start();
		void Stop();
		bool Running() const { return m_running.load(std::memory_order_acquire); }
		static int ThreadsEverStarted();   // test hook: the CameraOff test asserts it stays at its starting value
		static int GpuRefinersCreated();   // test hook (CE-R3-GPU-FORM): 0 when camera OFF or gpuPhotometric == false
		CameraModel::RefineGpuFailureCounters PhotoGpuFailures() const;
		// H2: the adapter the R3 GPU device was made on ("" until made; the reason when it could not be).
		std::string PhotoGpuAdapter() const;
		int LastPhotoUploadedPlanesForTest() const { return m_lastPhotoUploadedPlanes.load(std::memory_order_acquire); }

		// Render thread. True: queued (a thread, or ProcessQueued, runs it). False: the queue is full (counted, fitter reset requested),
		// or the worker was stopped (Stop() after Start(), no Start() since: FitCounters::refusedAfterStop, fitter reset requested).
		// Rebinds first (a changed lane generation is noticed here), then stamps the job with the lease's generation.
		bool Submit(const CameraFitJob& job);

		// ---- lane rebind (any thread; the camera link calls it every frame start) ----
		// Takes the lane's CURRENT lease from env.leaseSource; true when it differs (counted in FitCounters::rebound). The old lease
		// is released only when no publish in flight still holds it. No source (borrowed lease): never changes.
		bool Rebind();
		VpSkeleton::LaneLease Lease() const;   // a copy (shares the hold): safe to use after any rebuild
		uint64_t LaneGeneration() const;       // the held lease's generation (0 = borrowed or none)
		size_t Pending() const;

		// Fit + publish on the calling thread (the worker thread calls this too).
		PublishOutcome ProcessJob(const CameraFitJob& job);
		PublishOutcome PublishFit(const CameraFitJob& job, const CameraFitResult& fit);
		// AHEAD FIT (render thread, every Begin and AfterRender of frame renderSeq): the render position the parked results are judged
		// by; wakes the fitting thread to retry them. Without a thread (deterministic / tests) call RetryParked on the calling thread.
		void Tick(uint64_t renderSeq);
		size_t RetryParked();          // fitting thread (or the only thread): returns the parked results that ended
		size_t Parked() const;
		// GEM-127: the source numbering restarted (the vectors-valid epoch changed): the render position becomes renderSeq (not only
		// raised, as Tick does) and the results parked under the old numbering are ended at the next RetryParked (counted late).
		void ResetRenderPosition(uint64_t renderSeq = 0);
		uint64_t RenderPosition() const { return m_renderSeq.load(std::memory_order_acquire); }
		// Test hook: blocks until the queue is empty and the worker is idle (never used on the render thread).
		void WaitIdle();
		// Deterministic mode (no thread started): fit + publish every queued job on the calling thread, in order.
		size_t ProcessQueued();

	private:
		void Loop();
		// The publish into one lease (Claim -> pins -> stamp -> bytes -> pool -> Publish). countLate: count a refusal as late (the bridge).
		PublishOutcome PublishInto(const VpSkeleton::LaneLease& lease, const CameraFitJob& job, const CameraFitResult& fit, bool countLate);
		// The P7 fit field product (kCameraFitField): the fit's field is encoded into the product slot's own buffer and published with P7's
		// stamp, BEFORE P7 is published. `p7Lease` is the lease P7 goes into (the field lease must be of the same generation). False =
		// not published (no slot / no storage / no fit / another generation): P8 then has no field for that frame.
		bool PublishFitField(const VpSkeleton::LaneLease& p7Lease, bool bridgeTarget, const CameraFitJob& job, const VpIndicator::Stamp& honoured);
		struct ParkedResult
		{
			CameraFitJob job;
			CameraFitResult fit;
			bool onTimeDone = false;   // the on-time target was tried and refused for good (or does not exist)
		};
		// One attempt for a parked result: true = it ended (outcome set), false = keep it parked.
		bool TryParked(ParkedResult& p, uint64_t renderSeq, PublishOutcome& outcome);
		void Finish(const CameraFitJob& job, const CameraFitResult& fit, PublishOutcome o);
		struct GpuPhotometricState;
		void EnsureGpuPhotometric();
		void ReleaseGpuPhotometric();
		void UpdatePhotoGpuVram();
		void InvalidateGpuPhotometricCacheIfNeeded(const CameraFitJob& job, bool hasLuma);
		bool RunGpuPhotometric(uint64_t fromSeq, uint64_t toSeq, double budgetSeconds, bool blocking, const CameraModel::Params& model,
			const CameraModel::LumaPairView& luma, const CameraModel::Rect& picture,
			const CameraModel::InlierMask& mask, CameraModel::RefineResult& out);
		void RecordGpuPhotometricFailure(CameraModel::RefineGpuFailure kind);

		CameraFitProducer& m_producer;
		CameraFitEnv m_env;
		mutable std::mutex m_leaseMutex;      // guards m_lease (the render thread rebinds, the fit thread publishes)
		VpSkeleton::LaneLease m_lease;
		mutable std::mutex m_threadMutex;     // serializes Start / Stop / join across render and off-thread Original step-down
		mutable std::mutex m_mutex;
		std::condition_variable m_cv, m_idleCv;
		std::deque<CameraFitJob> m_queue;
		bool m_stop = false;
		std::atomic<bool> m_running{ false };
		// CE-SUBMIT-AFTER-STOP (under m_mutex): Stop() ran on a started worker and no Start() since. Distinct from !m_running, which is
		// also the deterministic mode (never started: ProcessQueued drains the queue on the calling thread, Submit must still queue).
		bool m_stopped = false;
		bool m_busy = false;
		bool m_tick = false;                  // AHEAD FIT: a Tick arrived (under m_mutex)
		std::atomic<uint64_t> m_renderSeq{ 0 };
		std::deque<ParkedResult> m_parked;    // the fitting thread only (or the one calling thread without a thread)
		std::atomic<size_t> m_parkedCount{ 0 };
		std::atomic<uint64_t> m_resetGen{ 0 };   // bumped by ResetRenderPosition (render thread)
		uint64_t m_resetSeen = 0;                // the fitting thread's copy: a difference drops the parked results
		std::unique_ptr<GpuPhotometricState> m_gpuPhoto;   // fitting thread ONLY (lazy-created, destroyed before Loop exits)
		mutable std::mutex m_gpuStatsMutex;
		CameraModel::RefineGpuFailureCounters m_gpuFailuresSnapshot;
		std::string m_gpuAdapterSnapshot;          // H2: PhotoGpuAdapter() (under m_gpuStatsMutex)
		double m_lastPairSeconds = 0;              // H2: the last known pair period (fit thread only): the R3 GPU collect budget
		std::atomic<int> m_lastPhotoUploadedPlanes{ 0 };
		std::thread m_thread;
	};
}
