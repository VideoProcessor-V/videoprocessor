// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "LongPairService.h"

#include <VP-V/core/PassTimerInbox.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace VpLongPair
{
	struct Request
	{
		uint64_t ticket = 0;
		std::vector<uint8_t> a, b;
		int w = 0, h = 0;
		bool hasHint = false;
		HintField hint;
		uint64_t epoch = 0;   // W1-C2a A7: the epoch source's epoch at submit
	};

	struct Service::Impl
	{
		Config config;
		mutable std::mutex mutex;         // queue, results, stats, status
		std::condition_variable wake;
		std::deque<Request> queue;
		std::map<uint64_t, Result> results;
		std::deque<uint64_t> resultOrder;
		uint64_t nextTicket = 1;
		Stats stats;
		Path lastPath = Path::None;
		Why lastWhy;
		bool stop = false;
		std::thread worker;
		// The matcher backend is used ONLY under backendMutex, and SetBackend takes the same mutex: once SetBackend returns, no
		// thread is inside (or about to enter) the old backend, so its owner may destroy it (a raw pointer copied out under
		// `mutex` and used after the unlock outlived its object).
		std::mutex backendMutex;
		ISeededBackend* backend = nullptr;
		const MotionValidity::State* epochSource = nullptr;   // guarded by mutex (W1-C2a A7)
		// CFA-4: the NVOF session's owner. Used ONLY under executorMutex (held across the blocking run) and SetNvofExecutor takes the
		// same mutex to replace it: once that returns, no thread is inside (or about to enter) the old owner. The pointer is guarded
		// by `mutex`.
		std::mutex executorMutex;
		std::shared_ptr<INvofExecutor> executor;

		explicit Impl(const Config& c) : config(c) {}

		static const char* NoSessionReason()
		{
			return "no NVOF session is bound (the vector engine's producer runs the long pair on its one session)";
		}

		// The pair on the producer's one NVOF session (hinted when a hint was supplied and bound); false + why = take the fallback.
		bool RunNvof(const Request& r, Field& out, std::string& why, bool& hintBound)
		{
			hintBound = false;
			if (!config.useNvof)
			{
				why = "long-pair NVOF off";
				return false;
			}
			std::lock_guard<std::mutex> executorLock(executorMutex);
			std::shared_ptr<INvofExecutor> owner;
			{
				std::lock_guard<std::mutex> lock(mutex);
				owner = executor;
			}
			if (!owner)
			{
				why = NoSessionReason();   // visible, not latched: binding the owner makes the next pair run on the session
				return false;
			}
			std::vector<int16_t> resampled;
			NvofJob job;
			job.lumaA = r.a.data();
			job.lumaB = r.b.data();
			job.w = r.w;
			job.h = r.h;
			if (r.hasHint && ResampleHint(r.hint, r.w, r.h, resampled))
				job.hint = &resampled;
			Field tmp;   // `out` is only set when the owner finished the whole pair
			if (!owner->RunNvofLongPair(job, tmp, why, hintBound))
			{
				hintBound = false;
				return false;
			}
			out = std::move(tmp);
			return true;
		}

		Result Process(const Request& r)
		{
			const auto t0 = std::chrono::steady_clock::now();
			Result res;
			res.ticket = r.ticket;
			res.why.hintSupplied = r.hasHint;
			std::string why;
			bool hintBound = false;
			const bool nvof = RunNvof(r, res.field, why, hintBound);
			if (nvof)
			{
				res.ok = true;
				res.path = hintBound ? Path::NvofHinted : Path::NvofUnhinted;
			}
			else
			{
				res.why.reason = why;
				res.field = Field();   // nothing from the failed NVOF attempt may leak into the fallback's result
				const HintField* hint = r.hasHint ? &r.hint : nullptr;
				std::string err;
				bool ok = false, usedBackend = false;
				{
					std::lock_guard<std::mutex> backendLock(backendMutex);
					if (backend)
					{
						usedBackend = true;
						ok = backend->Run(r.a.data(), r.b.data(), r.w, r.h, hint, res.field, err);
					}
				}
				if (!usedBackend)
					ok = SeededSearchPair(r.a.data(), r.b.data(), r.w, r.h, hint, res.field, config.searchRadius);
				res.ok = ok;
				res.path = ok ? Path::SeededSearch : Path::None;
				if (!ok)
				{
					res.error = err.empty() ? "seeded search failed" : err;
					res.why.reason = res.error;   // visible: a failed pair is not "idle"
				}
			}
			res.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			// MV4: the pass-timer route. Every long pair is posted (one per I frame: rare, so no sampling): the NVOF session's pair plus its
			// readback as the GPU group, the seeded-search fallback as CPU work, so the cost shows in the same readout as the producer's.
			if (res.ok && (res.path == Path::NvofHinted || res.path == Path::NvofUnhinted))
				PassTimers::Inbox::Motion().Post(PassTimers::Kind::CpuWait, PassTimers::Rows::kLongPairNvof, res.ms);   // wall time of the worker: a wait, never added to GPU totals
			else if (res.ok && res.path == Path::SeededSearch)
				PassTimers::Inbox::Motion().Post(PassTimers::Kind::CpuWork, PassTimers::Rows::kLongPairSeeded, res.ms);
			{
				std::lock_guard<std::mutex> lock(mutex);
				++stats.done;
				if (!res.ok) ++stats.failed;
				else if (res.path == Path::NvofHinted) ++stats.nvofHinted;
				else if (res.path == Path::NvofUnhinted) ++stats.nvofUnhinted;
				else ++stats.seeded;
				lastPath = res.path;
				lastWhy = res.why;
			}
			return res;
		}

		void Worker()
		{
			for (;;)
			{
				Request r;
				{
					std::unique_lock<std::mutex> lock(mutex);
					wake.wait(lock, [&] { return stop || !queue.empty(); });
					if (stop)
						return;
					r = std::move(queue.front());
					queue.pop_front();
				}
				Result res = Process(r);
				res.epoch = r.epoch;
				const uint64_t ticket = res.ticket;
				std::lock_guard<std::mutex> lock(mutex);
				results[ticket] = std::move(res);
				resultOrder.push_back(ticket);
				++stats.stored;
				// resultOrder holds exactly the tickets in `results` (TryTake removes its entry), so the bound counts live
				// results and each evicted result is counted once.
				while (results.size() > config.maxResults && !resultOrder.empty())
				{
					if (results.erase(resultOrder.front()) > 0)
						++stats.evicted;
					resultOrder.pop_front();
				}
			}
		}
	};

	Service::Service(const Config& config) : impl(new Impl(config))
	{
		impl->worker = std::thread([this] { impl->Worker(); });
	}

	Service::~Service()
	{
		{
			std::lock_guard<std::mutex> lock(impl->mutex);
			impl->stop = true;
		}
		impl->wake.notify_all();
		if (impl->worker.joinable())
			impl->worker.join();
	}

	void Service::SetNvofExecutor(std::shared_ptr<INvofExecutor> executor)
	{
		// Funnel 1 fix: never bypass executorMutex when clearing (executor == nullptr),
		// so SetNvofExecutor(nullptr) is a strict drain barrier for any in-flight RunNvofLongPair.
		if (executor != nullptr)
		{
			std::lock_guard<std::mutex> lock(impl->mutex);
			if (impl->executor == executor)
				return;
		}
		// Waits for a pair in flight on the old owner, then swaps (the old owner is no longer referenced by this service).
		std::lock_guard<std::mutex> executorLock(impl->executorMutex);
		std::lock_guard<std::mutex> lock(impl->mutex);
		impl->executor = std::move(executor);
	}

	bool Service::NvofExecutorBound() const
	{
		std::lock_guard<std::mutex> lock(impl->mutex);
		return impl->executor != nullptr;
	}

	void Service::SetBackend(ISeededBackend* backend)
	{
		// Waits for a Run in flight on the old backend: when this returns the old one is no longer referenced.
		std::lock_guard<std::mutex> lock(impl->backendMutex);
		impl->backend = backend;
	}

	static bool Fill(Request& r, const uint8_t* a, const uint8_t* b, int w, int h, const HintField* hint)
	{
		if (!a || !b || w < 32 || h < 32)
			return false;
		const size_t n = static_cast<size_t>(w) * h;
		r.a.assign(a, a + n);
		r.b.assign(b, b + n);
		r.w = w;
		r.h = h;
		r.hasHint = hint && hint->Valid();
		if (r.hasHint)
			r.hint = *hint;
		return true;
	}

	uint64_t Service::SubmitLongPair(const uint8_t* lumaA, const uint8_t* lumaB, int w, int h, const HintField* hint)
	{
		Request r;
		const bool ok = Fill(r, lumaA, lumaB, w, h, hint);
		uint64_t ticket = 0;
		{
			std::lock_guard<std::mutex> lock(impl->mutex);
			++impl->stats.submitted;
			if (!ok || impl->queue.size() >= impl->config.maxPending)
			{
				++impl->stats.refused;
				return 0;
			}
			ticket = impl->nextTicket++;
			r.ticket = ticket;
			if (impl->epochSource)
				r.epoch = impl->epochSource->Epoch();
			else
				++impl->stats.withoutEpochSource;
			impl->queue.push_back(std::move(r));
		}
		impl->wake.notify_one();
		return ticket;
	}

	bool Service::TryTake(uint64_t ticket, Result& out)
	{
		std::lock_guard<std::mutex> lock(impl->mutex);
		auto it = impl->results.find(ticket);
		if (it == impl->results.end())
			return false;
		// W1-C2a A7: a pair submitted before the epoch moved spans the discontinuity: refused (counted), never served.
		const bool stale = impl->epochSource && it->second.epoch != impl->epochSource->Epoch();
		if (stale)
			++impl->stats.staleEpoch;
		else
			out = std::move(it->second);
		impl->results.erase(it);
		impl->resultOrder.erase(std::remove(impl->resultOrder.begin(), impl->resultOrder.end(), ticket), impl->resultOrder.end());
		return !stale;
	}

	void Service::SetEpochSource(const MotionValidity::State* validity)
	{
		std::lock_guard<std::mutex> lock(impl->mutex);
		impl->epochSource = validity;
	}

	bool Service::EpochSourceBound() const
	{
		std::lock_guard<std::mutex> lock(impl->mutex);
		return impl->epochSource != nullptr;
	}

	Result Service::RunNow(const uint8_t* lumaA, const uint8_t* lumaB, int w, int h, const HintField* hint)
	{
		Request r;
		if (!Fill(r, lumaA, lumaB, w, h, hint))
		{
			Result bad;
			bad.error = "bad size or null plane";
			return bad;
		}
		return impl->Process(r);
	}

	Stats Service::GetStats() const
	{
		std::lock_guard<std::mutex> lock(impl->mutex);
		return impl->stats;
	}

	std::string Service::StatusLine() const
	{
		std::lock_guard<std::mutex> lock(impl->mutex);
		return VpLongPair::StatusLine(impl->lastPath, impl->lastWhy);
	}

	FallbackCatalog::Decision Service::CurrentDecision() const
	{
		std::lock_guard<std::mutex> lock(impl->mutex);
		return VpLongPair::Decision(impl->lastPath, impl->lastWhy);
	}
}
