// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// input.source_analysis/face: the PRODUCER of face.mask (kFaceMask) and its owner fill (CPU form).
//
// Data path (one producer, many readers; computed once per source frame on the decoded source, before the repairs):
//   SourceFrameTap sink "face" (frame-analysis worker; cost: one shared_ptr copy) -> single-slot mailbox (latest frame wins:
//   a frame replaced before the worker took it is counted as skipped and is later an Absence::NotRun, visible)
//   -> the unit's own worker thread: BuildModelInput -> Detector::Detect (DirectML) -> Pack -> the result ring (by seq)
//   -> the owner fill answers Acquire(kFaceMask, seq, Cpu) from the ring.
// The owner fill never runs the network itself (no inference on a reader's thread). A reader asking for a frame the worker has
// not reached yet gets a NON-latched pending (AcquireCause::ReadbackPending, retried at the next Acquire); a frame the worker
// skipped, or one older than the ring, is declined with its reason. Every decline names its Absence token.
//
// Retiring (face_detect off, Teardown): FaceMask::Retire(producer) never joins on the calling (Reconcile / lifecycle) thread: it signals
// stop, cuts a running ORT Run short, and hands the producer to a module-level reaper thread that joins and destroys it. A worker stuck
// in Detector::Open (session + DirectML compile) cannot be interrupted, so the reaper waits it out; ShutdownReaper (the SkeletonModule
// Shutdown path, never DllMain / the loader lock) waits a bounded time and counts an overrun. While a retire is pending the status says
// "Faces: stopping (detector busy)".
//
// Default OFF (face_detect = off): the SkeletonModule registers neither the sink nor the fill, so nothing is decoded, no thread
// exists and the product is never made (no cost); an Acquire then answers NoOwnerFill, and the Fallbacks line says
// "Faces: not detected (face_detect off)" only while a reader asked for it.
//
// Header-only apart from FaceDetector.cpp (the ONNX Runtime calls). C++14.

#include "FaceDetector.h"
#include "FaceMask.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/core/SkeletonAcquire.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace FaceMask
{
	constexpr const char* kUnitPath = "input/source_analysis/face";
	constexpr const char* kFallbackId = "product.face_mask";
	constexpr const char* kTapSinkName = "face";
	constexpr size_t kRingFrames = 16;   // results kept (the lag-0 readers read the render frame; the queue is <= ~250 ms deep)
	constexpr size_t kNoOfferFrames = kRingFrames;   // asked frames without any Offer before "no source luma" engages (see Lookup)

	struct ProducerStats {
		std::atomic<uint64_t> offered{ 0 };    // frames handed by the tap
		std::atomic<uint64_t> skipped{ 0 };    // replaced in the mailbox before the worker took them (NotRun)
		std::atomic<uint64_t> ran{ 0 };        // frames the detector ran on
		std::atomic<uint64_t> failed{ 0 };     // frames whose run failed
		std::atomic<uint64_t> truncated{ 0 };  // runs with more than kMaxFaces faces (the lowest scores dropped; flag kTruncated)
		std::atomic<uint64_t> served{ 0 };     // owner-fill answers with the product
		std::atomic<uint64_t> declined{ 0 };   // owner-fill declines (pending not counted)
		std::atomic<uint32_t> lastFaces{ 0 };
		std::atomic<uint32_t> lastRunUs{ 0 };
		std::atomic<uint8_t> lastAbsence{ uint8_t(Absence::None) };      // of the latest reader-asked decline / state
		std::atomic<uint8_t> lastRunAbsence{ uint8_t(Absence::None) };   // of the latest producer run (visible even before any reader wires up)
	};

	// What the Producer needs of a detector. The real one wraps FaceMask::Detector; tests inject one that blocks in Open / Detect.
	class DetectorInterface
	{
	public:
		virtual ~DetectorInterface() {}
		virtual bool Open(const DetectorConfig& cfg) = 0;
		virtual bool IsOpen() const = 0;
		virtual Absence State() const = 0;
		virtual std::string LastError() const = 0;
		virtual std::string DeviceName() const = 0;
		virtual bool Detect(const ModelInput& in, int srcW, int srcH, std::vector<Box>& faces, bool* truncated) = 0;
		virtual void RequestTerminate() = 0;   // any thread: cut the run in flight short (the detector may ignore it)
	};

	class RealDetector final : public DetectorInterface
	{
	public:
		bool Open(const DetectorConfig& cfg) override { return det_.Open(cfg); }
		bool IsOpen() const override { return det_.IsOpen(); }
		Absence State() const override { return det_.State(); }
		std::string LastError() const override { return det_.LastError(); }
		std::string DeviceName() const override { return det_.DeviceName(); }
		bool Detect(const ModelInput& in, int srcW, int srcH, std::vector<Box>& faces, bool* truncated) override
		{
			return det_.Detect(in, srcW, srcH, faces, truncated);
		}
		void RequestTerminate() override { det_.RequestTerminate(); }

	private:
		Detector det_;
	};

	using DetectorFactory = std::function<std::unique_ptr<DetectorInterface>()>;

	class Producer
	{
	public:
		struct Result {
			uint64_t seq = 0;
			Absence absence = Absence::None;
			std::vector<uint8_t> bytes;   // the product (absence == None)
			int width = 0, height = 0;
		};

		// `threaded` false: no worker; Offer() runs the frame synchronously (tests, and the CPU reference).
		// `factory` (optional, tests): makes the detector; empty or returning null = the real Detector.
		Producer(const DetectorConfig& cfg, bool threaded, DetectorFactory factory = DetectorFactory())
			: cfg_(cfg), threaded_(threaded), det_(MakeDetector(factory))
		{
			if (threaded_)
				worker_ = std::thread([this]() { Run(); });
		}
		~Producer() { Stop(); }
		Producer(const Producer&) = delete;
		Producer& operator=(const Producer&) = delete;

		// Signals stop and cuts a running detector Run short; returns at once (never joins).
		void RequestStop()
		{
			{
				std::lock_guard<std::mutex> lk(mu_);
				stop_ = true;
			}
			stopFlag_.store(true, std::memory_order_release);
			cv_.notify_all();
			det_->RequestTerminate();
		}

		// Blocking: RequestStop + join the worker (waits out a worker inside Detector::Open). Production retires via FaceMask::Retire.
		void Stop()
		{
			RequestStop();
			if (worker_.joinable())
				worker_.join();
		}

		// Resync / sequence-restart reset (called on SkeletonModule epoch bump or resync era >= 2): clears the mailbox,
		// result ring, and monotonic latestOffered_ tracking so a restarted sequence never falsely latches Absence::NotRun.
		void Reset()
		{
			std::lock_guard<std::mutex> lk(mu_);
			++generation_;
			hasMail_ = false;
			mail_ = VpSkeleton::SourceFrameView();
			inFlight_ = false;
			inFlightSeq_ = 0;
			anyOffered_ = false;
			latestOffered_ = 0;
			noOfferSeqs_ = 0;
			noOfferLastSeq_ = 0;
			ring_.clear();
			evicted_.clear();
			// A stale failure must not keep product.face_mask engaged after a resync: the next run (or reader) states the truth again.
			lastRunError_.clear();
			stats_->lastRunAbsence.store(uint8_t(Absence::None));
			stats_->lastAbsence.store(uint8_t(Absence::None));
		}

		// The tap sink (frame-analysis worker): never blocks on the detector.
		void Offer(const VpSkeleton::SourceFrameView& v)
		{
			++stats_->offered;
			if (!threaded_)
			{
				uint64_t gen = 0;
				{
					std::lock_guard<std::mutex> lk(mu_);
					gen = generation_;
				}
				Process(v, gen);
				return;
			}
			{
				std::lock_guard<std::mutex> lk(mu_);
				if (hasMail_)
				{
					++stats_->skipped;
					StoreLocked(Absent(mail_.seq, Absence::NotRun));
				}
				mail_ = v;
				hasMail_ = true;
				if (v.seq > latestOffered_ || !anyOffered_) latestOffered_ = v.seq;
				anyOffered_ = true;
			}
			cv_.notify_one();
		}

		// What the owner fill reads. True = `out` holds the frame's result (present or a definite absence); false = not reached yet.
		// With no Offer ever (face_detect on, nothing taps source luma) every frame would stay pending and no line would say so:
		// after kNoOfferFrames DISTINCT asked frames without an Offer the answer becomes the definite NoSource ("no source luma"),
		// which engages product.face_mask; the next Offer releases it (the lookup then finds results again).
		// kNoOfferFrames = kRingFrames: the ring holds one result per offered frame for the lag-0 readers, so a reader that has
		// asked for a full ring's worth of different frames and seen none offered has outlasted the whole queue depth (~250 ms).
		bool Lookup(uint64_t seq, Result& out) const
		{
			std::lock_guard<std::mutex> lk(mu_);
			for (const Result& r : ring_)
				if (r.seq == seq) { out = r; return true; }
			if (!anyOffered_ && !openFailed() && !(noOfferSeqs_ != 0 && noOfferLastSeq_ == seq))
			{
				noOfferLastSeq_ = seq;
				++noOfferSeqs_;
			}
			// Not in the ring: reached-and-evicted (or never offered) vs not reached yet.
			const bool pending = !openFailed() && ((inFlight_ && inFlightSeq_ == seq) || (hasMail_ && mail_.seq == seq) ||
			                                      ((!anyOffered_ && noOfferSeqs_ < kNoOfferFrames) || (anyOffered_ && seq > latestOffered_)));
			if (pending) return false;
			if (!openFailed() && std::find(evicted_.begin(), evicted_.end(), seq) != evicted_.end())
			{
				out = Absent(seq, Absence::Evicted);   // it had a result and left the ring before this read
				return true;
			}
			out = Absent(seq, openFailed() ? openAbsence_ : (anyOffered_ && seq <= latestOffered_ ? Absence::NotRun : Absence::NoSource));
			return true;
		}

		// The detector's state (None while open or not opened yet; else why it cannot run) and its message.
		Absence DetectorState() const { std::lock_guard<std::mutex> lk(mu_); return openAbsence_; }
		std::string DetectorError() const { std::lock_guard<std::mutex> lk(mu_); return openError_; }
		std::string LastRunError() const { std::lock_guard<std::mutex> lk(mu_); return lastRunError_; }
		std::string DeviceName() const { std::lock_guard<std::mutex> lk(mu_); return device_; }
		const std::shared_ptr<ProducerStats>& Stats() const { return stats_; }
		const DetectorConfig& Config() const { return cfg_; }

		// True when the DirectML open failed because the renderer's adapter was unknown or not found (the failure stays the visible
		// absence until an open succeeds). Only that failure is retried: a missing runtime or model is not.
		bool NeedsReopen() const
		{
			std::lock_guard<std::mutex> lk(mu_);
			return NeedsReopenLocked();
		}

		// Called by the owner at each reconcile (not per frame). With the SAME adapter LUID the producer was made for and a
		// NeedsReopen() failure, the next processed frame opens the detector again; returns whether that retry was requested.
		// A different LUID is not handled here: the owner recreates the producer for it.
		bool Reopen(uint64_t adapterLuid)
		{
			std::lock_guard<std::mutex> lk(mu_);
			if (adapterLuid != cfg_.adapterLuid || !NeedsReopenLocked())
				return false;
			reopenPending_ = true;
			return true;
		}

	private:
		bool openFailed() const { return openAbsence_ != Absence::None; }   // under mu_
		bool NeedsReopenLocked() const   // under mu_
		{
			return cfg_.backend == Backend::DirectMl && openAbsence_ == Absence::NoDevice
				&& (openError_ == kAdapterUnknownText || openError_ == kAdapterNotFoundText);
		}

		static std::unique_ptr<DetectorInterface> MakeDetector(const DetectorFactory& factory)
		{
			std::unique_ptr<DetectorInterface> d = factory ? factory() : std::unique_ptr<DetectorInterface>();
			return d ? std::move(d) : std::unique_ptr<DetectorInterface>(new RealDetector());
		}

		static Result Absent(uint64_t seq, Absence a)
		{
			Result r;
			r.seq = seq;
			r.absence = a;
			return r;
		}

		void StoreLocked(Result r)
		{
			for (Result& old : ring_)
				if (old.seq == r.seq) { old = std::move(r); return; }
			ring_.push_back(std::move(r));
			while (ring_.size() > kRingFrames)
			{
				if (ring_.front().absence != Absence::NotRun)   // a skipped frame stays NotRun: it never had a result to lose
				{
					evicted_.push_back(ring_.front().seq);
					if (evicted_.size() > kEvictedMemory)
						evicted_.pop_front();
				}
				ring_.pop_front();
			}
		}

		void Process(const VpSkeleton::SourceFrameView& v, uint64_t gen)
		{
			Result r;
			r.seq = v.seq;
			r.width = int(v.width);
			r.height = int(v.height);
			Grid g;
			g.width = r.width;
			g.height = r.height;
			std::string runError;
			if (!v.Valid())
				r.absence = Absence::NoSource;
			else if (!g.Valid())
				r.absence = Absence::BadGeometry;
			else
			{
				const bool retiring = stopFlag_.load(std::memory_order_acquire);   // no new session is built for a unit that is going away
				bool reopen = false;
				{
					std::lock_guard<std::mutex> lk(mu_);
					reopen = reopenPending_;
					reopenPending_ = false;
				}
				if (!retiring && (!opened_ || reopen))
				{
					opened_ = true;
					const bool ok = det_->Open(cfg_);
					std::lock_guard<std::mutex> lk(mu_);
					openAbsence_ = ok ? Absence::None : det_->State();
					openError_ = det_->LastError();
					device_ = det_->DeviceName();
				}
				if (retiring)
					r.absence = Absence::NotRun;
				else if (!det_->IsOpen())
					r.absence = det_->State() == Absence::None ? Absence::NoRuntime : det_->State();
				else
				{
					const auto t0 = std::chrono::steady_clock::now();
					ModelInput in;
					std::vector<Box> faces;
					bool truncated = false;
					if (!BuildModelInput(v, cfg_.maxModelWidth, in))
						r.absence = Absence::BadGeometry;
					else if (!det_->Detect(in, r.width, r.height, faces, &truncated))
					{
						r.absence = Absence::InferenceFailed;
						++stats_->failed;
						runError = det_->LastError();
					}
					else
					{
						Pack(g, faces, uint8_t(kDetectorRan | (truncated ? kTruncated : 0)), r.bytes);
						++stats_->ran;
						if (truncated) ++stats_->truncated;
						stats_->lastFaces.store(uint32_t(std::min<size_t>(faces.size(), kMaxFaces)));
					}
					stats_->lastRunUs.store(uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()));
				}
			}
			std::lock_guard<std::mutex> lk(mu_);
			if (gen != generation_)
				return;   // superseded by Reset() while in flight: neither the ring nor the run telemetry of the restarted sequence changes
			stats_->lastRunAbsence.store(uint8_t(r.absence));
			lastRunError_ = runError;
			if (!threaded_)
			{
				if (v.seq > latestOffered_ || !anyOffered_) latestOffered_ = v.seq;
				anyOffered_ = true;
			}
			StoreLocked(std::move(r));
		}

		void Run()
		{
			for (;;)
			{
				VpSkeleton::SourceFrameView v;
				uint64_t gen = 0;
				{
					std::unique_lock<std::mutex> lk(mu_);
					cv_.wait(lk, [this]() { return stop_ || hasMail_; });
					if (stop_) return;
					v = mail_;
					mail_ = VpSkeleton::SourceFrameView();   // the plane is released as soon as the frame is processed
					hasMail_ = false;
					inFlight_ = true;
					inFlightSeq_ = v.seq;
					gen = generation_;
				}
				Process(v, gen);
				std::lock_guard<std::mutex> lk(mu_);
				if (generation_ == gen)
					inFlight_ = false;
			}
		}

		static constexpr size_t kEvictedMemory = 256;   // evicted seqs remembered (bounded)

		const DetectorConfig cfg_;
		const bool threaded_;
		std::unique_ptr<DetectorInterface> det_;   // worker thread only, except RequestTerminate() (thread-safe by contract)
		std::atomic<bool> stopFlag_{ false };
		bool opened_ = false;                // worker thread only
		bool reopenPending_ = false;         // under mu_: Reopen() asked for another open at the next processed frame
		mutable std::mutex mu_;
		std::condition_variable cv_;
		bool stop_ = false;
		uint64_t generation_ = 0;
		bool hasMail_ = false;
		VpSkeleton::SourceFrameView mail_;
		bool inFlight_ = false;
		uint64_t inFlightSeq_ = 0;
		bool anyOffered_ = false;
		uint64_t latestOffered_ = 0;
		mutable size_t noOfferSeqs_ = 0;         // under mu_: distinct frames asked while nothing was ever offered
		mutable uint64_t noOfferLastSeq_ = 0;    // under mu_: the last frame counted in noOfferSeqs_
		std::deque<Result> ring_;
		std::deque<uint64_t> evicted_;       // seqs of results that left the full ring (under mu_)
		Absence openAbsence_ = Absence::None;
		std::string openError_;
		std::string lastRunError_;
		std::string device_;
		std::shared_ptr<ProducerStats> stats_ = std::make_shared<ProducerStats>();
		std::thread worker_;                 // last: started after every member above exists
	};

	// ---- the reaper: joins and destroys retired producers off the calling thread ------------------------------------------------
	// One module-level thread, created on the first Retire and exiting when the queue drains (a later Retire starts a new one). It owns a
	// shared_ptr to every pending producer, so the worker's state outlives the renderer / host that retired it. On Windows, the reaper
	// thread holds an HMODULE refcount acquired via GetModuleHandleExW(FROM_ADDRESS) and releases it via FreeLibraryAndExitThread(mod, 0)
	// after destroying all C++ state, preventing 0xC0000005 AV even under abrupt FreeLibrary(dll).
	inline void PinEnclosingModuleForDetach() noexcept
	{
#if defined(_WIN32)
		HMODULE pinned = nullptr;
		(void)GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			reinterpret_cast<LPCWSTR>(&PinEnclosingModuleForDetach),
			&pinned);
#endif
	}

	struct ReaperState {
		std::mutex mu;
		std::condition_variable idle;
		std::deque<std::shared_ptr<Producer>> queue;
		std::thread thread;                   // fallback if Win32 module refcount is unavailable (and legacy test compat)
#if defined(_WIN32)
		HANDLE winThread = nullptr;           // guarded by mu; Win32 reaper thread holding HMODULE refcount
#endif
		bool running = false;                 // under mu
		std::atomic<size_t> pending{ 0 };     // retired, not yet joined
		std::atomic<uint64_t> overdue{ 0 };   // shutdown waits that exceeded their bound
		std::atomic<int> liveThreads{ 0 };

		~ReaperState()
		{
			// Never join/wait inside a static destructor (DllMain DLL_PROCESS_DETACH holds the OS loader lock).
			// Normal shutdown drains and joins via ShutdownReaper() prior to DLL unload.
#if defined(_WIN32)
			if (winThread)
			{
				CloseHandle(winThread);
				winThread = nullptr;
			}
#endif
			if (thread.joinable())
			{
				PinEnclosingModuleForDetach();
				thread.detach();
			}
		}
	};

	inline const std::shared_ptr<ReaperState>& Reaper()
	{
		static const std::shared_ptr<ReaperState> state = std::make_shared<ReaperState>();
		return state;
	}

	inline void ReaperLoop(std::shared_ptr<ReaperState> rs)
	{
		std::unique_lock<std::mutex> lk(rs->mu);
		for (;;)
		{
			if (rs->queue.empty())
			{
				rs->running = false;
				rs->liveThreads.fetch_sub(1, std::memory_order_acq_rel);
				rs->idle.notify_all();
				return;
			}
			std::shared_ptr<Producer> p = std::move(rs->queue.front());
			rs->queue.pop_front();
			lk.unlock();
			if (p)
			{
				try
				{
					p->Stop();    // joins the worker (it was already told to stop; a worker inside Open finishes it first)
				}
				catch (...)
				{
				}
				p.reset();    // the last reference goes here unless the memo's fill still holds one
			}
			lk.lock();
			rs->pending.fetch_sub(1, std::memory_order_acq_rel);
		}
	}

#if defined(_WIN32)
	struct ReaperThreadCtx
	{
		std::shared_ptr<ReaperState> rs;
		HMODULE mod = nullptr;
	};

	inline DWORD WINAPI ReaperThreadProc(LPVOID param) noexcept
	{
		ReaperThreadCtx* ctx = static_cast<ReaperThreadCtx*>(param);
		HMODULE mod = nullptr;
		if (ctx)
		{
			mod = ctx->mod;
			try
			{
				ReaperLoop(std::move(ctx->rs));
			}
			catch (...)
			{
			}
			// Destroy ctx before FreeLibraryAndExitThread so zero stack/heap DLL objects survive unload.
			delete ctx;
		}
		if (mod)
			FreeLibraryAndExitThread(mod, 0);
		return 0;
	}
#endif

	// Non-blocking retire (pinned). Signals stop, cuts a running Run short and hands the producer to the reaper.
	inline void Retire(std::shared_ptr<Producer> p)
	{
		if (!p)
			return;
		p->RequestStop();
		const std::shared_ptr<ReaperState> rs = Reaper();
#if defined(_WIN32)
		HANDLE prevWinThread = nullptr;
#endif
		std::thread prevStdThread;
		bool launched = false;
		{
			std::lock_guard<std::mutex> lk(rs->mu);
			rs->queue.push_back(p);
			rs->pending.fetch_add(1, std::memory_order_acq_rel);
			if (rs->running)
				return;
#if defined(_WIN32)
			prevWinThread = rs->winThread;
			rs->winThread = nullptr;
#endif
			if (rs->thread.joinable())
				prevStdThread = std::move(rs->thread);
			rs->running = true;
			rs->liveThreads.fetch_add(1, std::memory_order_acq_rel);
#if defined(_WIN32)
			HMODULE mod = nullptr;
			if (GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
				reinterpret_cast<LPCWSTR>(&ReaperThreadProc),
				&mod) && mod)
			{
				ReaperThreadCtx* ctx = nullptr;
				HANDLE hThread = nullptr;
				try
				{
					ctx = new ReaperThreadCtx{ rs, mod };
					hThread = CreateThread(nullptr, 0, &ReaperThreadProc, ctx, 0, nullptr);
				}
				catch (...)
				{
					hThread = nullptr;
				}
				if (hThread)
				{
					rs->winThread = hThread;
					launched = true;
				}
				else
				{
					delete ctx;
					FreeLibrary(mod);
				}
			}
			else
#endif
			{
				try
				{
					rs->thread = std::thread([rs]() { ReaperLoop(rs); });
					launched = true;
				}
				catch (...)
				{
				}
			}
			if (!launched)
			{
				rs->running = false;
				rs->liveThreads.fetch_sub(1, std::memory_order_acq_rel);
				rs->queue.pop_back();
				rs->pending.fetch_sub(1, std::memory_order_acq_rel);
			}
		}
#if defined(_WIN32)
		if (prevWinThread)
		{
			WaitForSingleObject(prevWinThread, INFINITE);
			CloseHandle(prevWinThread);
		}
#endif
		if (prevStdThread.joinable())
			prevStdThread.join();
		if (launched)
			return;
		try
		{
			p->Stop();   // no thread could be made (resource exhaustion): join here rather than leak a running worker
		}
		catch (...)
		{
		}
	}

	// Waits (bounded) for the reaper to drain; call from the SkeletonModule Shutdown path, never from DllMain. False = it overran the
	// bound: counted (RetireStatus().overdue) and the reaper thread is detached, still finishing in the background.
	inline bool ShutdownReaper(std::chrono::milliseconds bound)
	{
		const std::shared_ptr<ReaperState> rs = Reaper();
#if defined(_WIN32)
		HANDLE joinWinThread = nullptr;
#endif
		std::thread joinStdThread;
		{
			std::unique_lock<std::mutex> lk(rs->mu);
			if (!rs->idle.wait_for(lk, bound, [&rs]() { return !rs->running; }))
			{
				rs->overdue.fetch_add(1, std::memory_order_acq_rel);
#if defined(_WIN32)
				if (rs->winThread)
				{
					// Thread holds its own HMODULE refcount released via FreeLibraryAndExitThread.
					CloseHandle(rs->winThread);
					rs->winThread = nullptr;
				}
#endif
				if (rs->thread.joinable())
				{
					PinEnclosingModuleForDetach();
					rs->thread.detach();
				}
				return false;
			}
#if defined(_WIN32)
			joinWinThread = rs->winThread;
			rs->winThread = nullptr;
#endif
			if (rs->thread.joinable())
				joinStdThread = std::move(rs->thread);
		}
#if defined(_WIN32)
		if (joinWinThread)
		{
			WaitForSingleObject(joinWinThread, INFINITE);
			CloseHandle(joinWinThread);
		}
#endif
		if (joinStdThread.joinable())
			joinStdThread.join();
		return true;
	}

	struct RetireState {
		size_t pending = 0;     // producers retired and not yet joined
		uint64_t overdue = 0;   // shutdown waits that exceeded their bound
		int threads = 0;        // reaper threads alive (0 once drained)
	};

	inline RetireState RetireStatus()
	{
		const std::shared_ptr<ReaperState>& rs = Reaper();
		RetireState s;
		s.pending = rs->pending.load();
		s.overdue = rs->overdue.load();
		s.threads = rs->liveThreads.load();
		return s;
	}

	// The status text while a retire is pending or a shutdown wait overran; empty when neither.
	inline std::string RetireNote()
	{
		const RetireState s = RetireStatus();
		if (s.pending != 0)
			return "Faces: stopping (detector busy)" + (s.overdue != 0 ? "; " + std::to_string(s.overdue) + " shutdown wait(s) exceeded the bound" : std::string());
		if (s.overdue != 0)
			return "Faces: " + std::to_string(s.overdue) + " shutdown wait(s) for the detector exceeded the bound";
		return std::string();
	}

	// The owner fill of kFaceMask, CPU form. Default variant only; the bytes are the Pack() layout of FaceMask.h.
	inline VpSkeleton::OwnerFill MakeOwnerFill(std::shared_ptr<Producer> producer)
	{
		using namespace VpSkeleton;
		OwnerFill f;
		f.fill = [producer](const OwnerFillRequest& req, SkeletonMemo&, OwnerFillOutput& out) -> bool {
			if (!producer || req.form != AcquireForm::Cpu)
			{
				out.declineReason = "Faces: not detected (CPU form only)";
				return false;
			}
			Producer::Result r;
			if (!producer->Lookup(req.seq, r))
			{
				out.pending = true;   // the worker has not reached this frame yet: retried, never latched
				out.declineReason = "Faces: detector has not reached this frame yet";
				return false;
			}
			const std::shared_ptr<ProducerStats>& st = producer->Stats();
			if (r.absence != Absence::None)
			{
				++st->declined;
				st->lastAbsence.store(uint8_t(r.absence));
				out.declineReason = std::string("Faces: not detected (") + Token(r.absence) + ")";
				return false;
			}
			++st->served;
			st->lastAbsence.store(uint8_t(Absence::None));
			out.bytes = r.bytes;
			out.gpu.width = r.width > 0 ? static_cast<uint32_t>(r.width) : 0u;
			out.gpu.height = r.height > 0 ? static_cast<uint32_t>(r.height) : 0u;
			return true;
		};
		f.variantAxes = 0;
		f.reserveBytes = 0;
		f.jobClass = JobClass::Derived;
		return f;
	}

	// The Fallbacks line "product.face_mask" (FallbackCatalog ProductEntries): "Faces: not detected (<reason>): readers that asked for
	// the face mask run without face protection". Engaged while face_detect is on and the detector cannot run or the latest asked
	// frame was declined, or while face_detect is off and a reader asked for faces (`askedWhileOff`). Released while served.
	inline FallbackCatalog::Decision NotDetected(const std::string& reason)
	{
		return FallbackCatalog::Engaged(kFallbackId, "Faces: not detected (" + reason + "): readers that asked for the face mask run without face protection");
	}

	inline FallbackCatalog::Decision StatusDecision(bool enabled, const Producer* p, bool registered, bool askedWhileOff,
	                                                const std::string& registrationWhy = std::string())
	{
		const std::string retiring = RetireNote();
		if (!retiring.empty())
			return FallbackCatalog::Engaged(kFallbackId, retiring + ": readers that asked for the face mask run without face protection");
		if (!enabled)
			return askedWhileOff ? NotDetected(Token(Absence::Off)) : FallbackCatalog::Released(kFallbackId);
		if (!registered)
			return NotDetected("owner fill not registered: " + (registrationWhy.empty() ? std::string("refused") : registrationWhy));
		if (!p)
			return NotDetected(Token(Absence::NoSource));
		const Absence det = p->DetectorState();
		if (det != Absence::None)
		{
			const std::string err = p->DetectorError();
			return NotDetected(std::string(Token(det)) + (err.empty() ? std::string() : ": " + err));
		}
		const Absence lastRun = Absence(p->Stats()->lastRunAbsence.load());
		if (lastRun != Absence::None)
		{
			const std::string err = p->LastRunError();
			return NotDetected(std::string(Token(lastRun)) + (err.empty() ? std::string() : ": " + err));
		}
		const Absence last = Absence(p->Stats()->lastAbsence.load());
		if (last != Absence::None)
			return NotDetected(Token(last));
		return FallbackCatalog::Released(kFallbackId);
	}

	// The `skeleton status` / Ctrl+Alt+D / Config status line ("faces: ..."); it is not part of the Ctrl+I overlay.
	inline std::string StatusLine(bool enabled, const Producer* p)
	{
		const std::string retiring = RetireNote();
		if (!enabled)
			return retiring.empty() ? std::string("faces: off (face_detect off)") : "faces: off (face_detect off); " + retiring;
		if (!p)
			return "faces: not detected (no source luma)";
		const Absence det = p->DetectorState();
		if (det != Absence::None)
			return std::string("faces: not detected (") + Token(det) + ")";
		const ProducerStats& s = *p->Stats();
		const Absence lastRun = Absence(s.lastRunAbsence.load());
		const Absence last = Absence(s.lastAbsence.load());
		const std::string dev = p->DeviceName();
		std::string line = "faces: on (" + (dev.empty() ? std::string("pending open") : dev) + "), " +
			std::to_string(s.lastFaces.load()) + " face(s), " +
			std::to_string((s.lastRunUs.load() + 500) / 1000) + " ms per run, " + std::to_string(s.ran.load()) + " run / " +
			std::to_string(s.skipped.load()) + " skipped / " + std::to_string(s.failed.load()) + " failed";
		if (s.truncated.load() != 0)
			line += ", " + std::to_string(s.truncated.load()) + " run(s) over " + std::to_string(kMaxFaces) + " faces (lowest dropped)";
		if (lastRun != Absence::None)
		{
			const std::string err = p->LastRunError();
			line += std::string("; last run failed (") + Token(lastRun) + (err.empty() ? std::string() : ": " + err) + ")";
		}
		if (last != Absence::None && last != lastRun)
			line += std::string("; last asked frame not detected (") + Token(last) + ")";
		if (!retiring.empty())
			line += "; " + retiring;
		return line;
	}
}
