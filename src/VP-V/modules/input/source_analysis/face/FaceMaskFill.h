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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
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
		Producer(const DetectorConfig& cfg, bool threaded) : cfg_(cfg), threaded_(threaded)
		{
			if (threaded_)
				worker_ = std::thread([this]() { Run(); });
		}
		~Producer() { Stop(); }
		Producer(const Producer&) = delete;
		Producer& operator=(const Producer&) = delete;

		void Stop()
		{
			{
				std::lock_guard<std::mutex> lk(mu_);
				stop_ = true;
			}
			cv_.notify_all();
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
			ring_.clear();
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
		bool Lookup(uint64_t seq, Result& out) const
		{
			std::lock_guard<std::mutex> lk(mu_);
			for (const Result& r : ring_)
				if (r.seq == seq) { out = r; return true; }
			// Not in the ring: reached-and-evicted (or never offered) vs not reached yet.
			const bool pending = !openFailed() && ((inFlight_ && inFlightSeq_ == seq) || (hasMail_ && mail_.seq == seq) ||
			                                      (!anyOffered_ || seq > latestOffered_));
			if (pending) return false;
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
				ring_.pop_front();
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
				bool reopen = false;
				{
					std::lock_guard<std::mutex> lk(mu_);
					reopen = reopenPending_;
					reopenPending_ = false;
				}
				if (!opened_ || reopen)
				{
					opened_ = true;
					const bool ok = det_.Open(cfg_);
					std::lock_guard<std::mutex> lk(mu_);
					openAbsence_ = ok ? Absence::None : det_.State();
					openError_ = det_.LastError();
					device_ = det_.DeviceName();
				}
				if (!det_.IsOpen())
					r.absence = det_.State() == Absence::None ? Absence::NoRuntime : det_.State();
				else
				{
					const auto t0 = std::chrono::steady_clock::now();
					ModelInput in;
					std::vector<Box> faces;
					bool truncated = false;
					if (!BuildModelInput(v, cfg_.maxModelWidth, in))
						r.absence = Absence::BadGeometry;
					else if (!det_.Detect(in, r.width, r.height, faces, &truncated))
					{
						r.absence = Absence::InferenceFailed;
						++stats_->failed;
						runError = det_.LastError();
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
			stats_->lastRunAbsence.store(uint8_t(r.absence));
			std::lock_guard<std::mutex> lk(mu_);
			lastRunError_ = runError;
			if (gen != generation_)
				return;   // superseded by Reset() while in flight: do not pollute the restarted sequence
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

		const DetectorConfig cfg_;
		const bool threaded_;
		Detector det_;                       // worker thread only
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
		std::deque<Result> ring_;
		Absence openAbsence_ = Absence::None;
		std::string openError_;
		std::string lastRunError_;
		std::string device_;
		std::shared_ptr<ProducerStats> stats_ = std::make_shared<ProducerStats>();
		std::thread worker_;                 // last: started after every member above exists
	};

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

	// The Ctrl+I / Config status line ("faces: ...").
	inline std::string StatusLine(bool enabled, const Producer* p)
	{
		if (!enabled)
			return "faces: off (face_detect off)";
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
		return line;
	}
}
