// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// IVectorEngine long-pair service (doc 72 "Service: I-to-I long-range flow"): SubmitLongPair(lumaA, lumaB, hintField) ->
// async forward/backward field + cost on the NVOF 4x4 grid of half luma, once per detected I (previous I vs new I),
// seeded with TD's composed trail field. NOT a skeleton product: the pair distance is the measured GOP length.
//
// Paths (never silent): the producer's ONE NVOF session (CFA-4: the long pair is its third job class, external hints on that
// session, INvofExecutor in LongPairNvof.h) when the producer can run it; otherwise the matcher seeded search (the CPU reference
// in SeededSearch.h, or the matcher backend P5a binds through ISeededBackend) with the visible entry LongPair::Decision /
// StatusLine ("motion: long-pair seeded search (NVOF with hints unavailable: <reason>)"). A pair submitted WITHOUT a hint runs
// the same session unhinted (not a fallback). The service owns no GPU object and no NVOF session any more.
//
// Inputs are CPU 8-bit half-luma planes (as the look-ahead producer's HalfLuma8 makes them); the service copies them on submit.
// Its own thread only queues, resamples the hint, waits for the producer and runs the CPU fallback; GPU work is the producer's.
// Bound to IVectorEngine through VectorEngine::SubmitLongPairPlanes (CFA-4).
#pragma once

#include "LongPairTypes.h"
#include "LongPairNvof.h"
#include "SeededSearch.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace MotionValidity { class State; }

namespace VpLongPair
{
	// The matcher's seeded search, bound at P5a; the default (null) is the CPU reference.
	class ISeededBackend
	{
	public:
		virtual ~ISeededBackend() {}
		virtual const char* Name() const = 0;
		virtual bool Run(const uint8_t* lumaA, const uint8_t* lumaB, int w, int h, const HintField* hint, Field& out, std::string& error) = 0;
	};

	struct Result
	{
		uint64_t ticket = 0;
		bool ok = false;
		Path path = Path::None;
		Why why;                 // hint supplied? why the hinted session did not run
		Field field;
		std::string error;       // set when !ok (no path could produce a field)
		double ms = 0.0;
		uint64_t epoch = 0;      // W1-C2a A7: the epoch source's epoch at submit (0 = no epoch source bound)
	};

	struct Config
	{
		bool useNvof = true;      // code default; false = seeded search only (tests, machines without the engine)
		int searchRadius = kSearchRadius;
		size_t maxPending = 2;    // beyond this a submit is refused (counted), never queued without bound
		size_t maxResults = 8;
	};

	struct Stats
	{
		uint64_t submitted = 0, refused = 0, done = 0, nvofHinted = 0, nvofUnhinted = 0, seeded = 0, failed = 0;
		uint64_t stored = 0;    // results published by the worker (async tickets)
		uint64_t evicted = 0;   // untaken results dropped because more than Config::maxResults were waiting (each counted once)
		uint64_t staleEpoch = 0;          // W1-C2a A7: finished results refused by TryTake because the epoch moved after submit
		uint64_t withoutEpochSource = 0;  // submits accepted while no epoch source was bound (must stay 0 once wired)
	};

	class Service
	{
	public:
		explicit Service(const Config& config = Config());
		~Service();
		Service(const Service&) = delete;
		Service& operator=(const Service&) = delete;

		// CFA-4: the session's owner (the look-ahead producer). REQUIRED for the NVOF path: until it is bound every pair takes the visible
		// seeded-search path ("no NVOF session is bound ..."). The service keeps the owner alive while a pair runs on it; binding another
		// (or null) waits for a pair in flight on the old one, so never call it from inside INvofExecutor::RunNvofLongPair.
		void SetNvofExecutor(std::shared_ptr<INvofExecutor> executor);
		bool NvofExecutorBound() const;

		// W1-C2a A7 (doc 88 gap 6) RESYNC CONTRACT: the owner that wires this service to IVectorEngine MUST bind the engine's
		// vectors-valid state here BEFORE the first submit. Each submit records that state's epoch; TryTake refuses (counts
		// Stats::staleEpoch, returns false) a result whose epoch moved since (a resync, seek, gap, format or settings change:
		// the I-to-I pair spans the discontinuity). Null unbinds. `validity` must outlive the service or be unbound first.
		// Unbound submits still run (tests, bench) and are counted in Stats::withoutEpochSource.
		void SetEpochSource(const MotionValidity::State* validity);
		bool EpochSourceBound() const;

		// Async: copies the planes and the hint, returns a ticket (> 0), or 0 when refused (bad size / queue full).
		uint64_t SubmitLongPair(const uint8_t* lumaA, const uint8_t* lumaB, int w, int h, const HintField* hint);
		// Non-blocking: moves the finished result for `ticket` out; false while pending / unknown.
		bool TryTake(uint64_t ticket, Result& out);
		// Synchronous (tests, the bench dump): same path logic on the calling thread (the producer still runs the NVOF part).
		Result RunNow(const uint8_t* lumaA, const uint8_t* lumaB, int w, int h, const HintField* hint);

		// Blocks while a pair is inside the old backend's Run, so the caller may destroy the old backend once this returns.
		// Never call it from inside ISeededBackend::Run (self-deadlock).
		void SetBackend(ISeededBackend* backend);
		Stats GetStats() const;
		// The visible-status state of the most recent finished pair.
		std::string StatusLine() const;
		FallbackCatalog::Decision CurrentDecision() const;

	private:
		struct Impl;
		std::unique_ptr<Impl> impl;
	};
}
