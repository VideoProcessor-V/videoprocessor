// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Persistent single-worker upload queue for native RGB early upload
// (LvrHostIngressAndQueue.cpp). Eliminates per-frame OS thread teardown,
// thread.join()-under-mutex, and _beginthreadex PEB loader-lock acquisition
// while the caller holds LibplaceboVideoRenderer::m_queueMutex.

#include <DebugLog.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace VpEarlyUpload
{
	template <typename JobT>
	class PersistentJobWorker : public std::enable_shared_from_this<PersistentJobWorker<JobT>>
	{
	public:
		using Ptr = std::shared_ptr<PersistentJobWorker<JobT>>;
		using OwnerOfFn = std::function<const void*(const JobT&)>;
		using RunJobFn = std::function<void(const JobT&)>;
		using CancelJobFn = std::function<void(const JobT&)>;

		static Ptr Create(OwnerOfFn ownerOf, RunJobFn runJob, CancelJobFn cancelJob,
			void (*pinModuleOnDetach)() = nullptr)
		{
			return Ptr(new PersistentJobWorker<JobT>(
				std::move(ownerOf), std::move(runJob), std::move(cancelJob), pinModuleOnDetach));
		}

		PersistentJobWorker(const PersistentJobWorker&) = delete;
		PersistentJobWorker& operator=(const PersistentJobWorker&) = delete;

		~PersistentJobWorker()
		{
			if (thread_.joinable())
			{
				if (pinModuleOnDetach_)
					pinModuleOnDetach_();
				thread_.detach();
			}
		}

		// Enqueues `job` onto the persistent worker thread without ever calling
		// thread_.join() under `mu_`. If Shutdown() previously joined the worker,
		// transparently restarts one persistent worker for the new session.
		bool Enqueue(JobT job) noexcept
		{
			std::thread staleThread;
			std::unique_lock<std::mutex> lk(mu_);
			if (stopping_)
			{
				if (running_)
				{
					lk.unlock();
					if (cancelJob_)
						cancelJob_(job);
					return false;
				}
				stopping_ = false;
			}
			queue_.push_back(std::move(job));
			if (running_)
			{
				workCv_.notify_one();
				return true;
			}
			if (thread_.joinable())
				staleThread = std::move(thread_);
			running_ = true;
			++spawnCount_;
			const Ptr self = this->shared_from_this();
			try
			{
				thread_ = std::thread([self]() { self->Loop(); });
			}
			catch (...)
			{
				activeOwner_ = nullptr;
				running_ = false;
				--spawnCount_;
				std::deque<JobT> drained;
				drained.swap(queue_);
				idleCv_.notify_all();
				lk.unlock();
				if (staleThread.joinable())
					staleThread.join();
				if (cancelJob_)
				{
					for (const JobT& pending : drained)
						cancelJob_(pending);
				}
				return false;
			}
			lk.unlock();
			if (staleThread.joinable())
				staleThread.join();
			return true;
		}

		// Cancels queued-but-unstarted jobs belonging to `target` and waits for any
		// currently executing job belonging to `target` to finish.
		void DrainOwner(const void* target) noexcept
		{
			if (!target)
				return;
			try
			{
				std::unique_lock<std::mutex> lk(mu_);
				for (;;)
				{
					std::deque<JobT> purged;
					for (auto it = queue_.begin(); it != queue_.end();)
					{
						if (ownerOf_ && ownerOf_(*it) == target)
						{
							purged.push_back(std::move(*it));
							it = queue_.erase(it);
						}
						else
						{
							++it;
						}
					}
					if (!purged.empty())
					{
						lk.unlock();
						if (cancelJob_)
						{
							for (const JobT& p : purged)
								cancelJob_(p);
						}
						purged.clear();
						lk.lock();
						continue;
					}
					if (activeOwner_ == target && workerTid_ != std::this_thread::get_id() && thread_.get_id() != std::this_thread::get_id())
					{
						idleCv_.wait(lk, [this, target]() { return activeOwner_ != target; });
						continue;
					}
					break;
				}
			}
			catch (...)
			{
			}
		}

		// Waits until all currently queued and active jobs finish without stopping the worker.
		void WaitIdle() noexcept
		{
			std::unique_lock<std::mutex> lk(mu_);
			if (workerTid_ == std::this_thread::get_id() || thread_.get_id() == std::this_thread::get_id())
				return;
			idleCv_.wait(lk, [this]() { return (queue_.empty() && activeOwner_ == nullptr && !busy_) || !running_; });
		}

		// Cooperative shutdown (never called from DllMain): cancels queued jobs,
		// moves `thread_` out under `mu_`, and joins strictly OUTSIDE `mu_`.
		void Shutdown() noexcept
		{
			try
			{
				std::deque<JobT> purged;
				std::thread toJoin;
				{
					std::unique_lock<std::mutex> lk(mu_);
					stopping_ = true;
					purged.swap(queue_);
					workCv_.notify_all();
					const bool onWorker = (workerTid_ == std::this_thread::get_id()) ||
						(thread_.get_id() == std::this_thread::get_id());
					if (thread_.joinable() && !onWorker)
						toJoin = std::move(thread_);
					else if (running_ && !onWorker)
						idleCv_.wait(lk, [this]() { return !running_; });
				}
				if (cancelJob_)
				{
					for (const JobT& p : purged)
						cancelJob_(p);
				}
				purged.clear();
				if (toJoin.joinable())
					toJoin.join();
			}
			catch (...)
			{
			}
		}

		std::thread::id WorkerThreadId() const noexcept
		{
			std::lock_guard<std::mutex> lk(mu_);
			return thread_.get_id();
		}

		uint64_t SpawnCount() const noexcept
		{
			std::lock_guard<std::mutex> lk(mu_);
			return spawnCount_;
		}

		bool IsRunning() const noexcept
		{
			std::lock_guard<std::mutex> lk(mu_);
			return running_;
		}

	private:
		PersistentJobWorker(OwnerOfFn ownerOf, RunJobFn runJob, CancelJobFn cancelJob,
			void (*pinModuleOnDetach)())
			: ownerOf_(std::move(ownerOf))
			, runJob_(std::move(runJob))
			, cancelJob_(std::move(cancelJob))
			, pinModuleOnDetach_(pinModuleOnDetach)
		{
		}

		void Loop() noexcept
		{
			std::unique_lock<std::mutex> lk(mu_);
			workerTid_ = std::this_thread::get_id();
			for (;;)
			{
				workCv_.wait(lk, [this]() { return !queue_.empty() || stopping_; });
				if (queue_.empty() && stopping_)
				{
					activeOwner_ = nullptr;
					busy_ = false;
					running_ = false;
					workerTid_ = std::thread::id{};
					idleCv_.notify_all();
					return;
				}
				if (queue_.empty())
					continue;
				JobT job = std::move(queue_.front());
				queue_.pop_front();
				const void* jobOwner = nullptr;
				if (ownerOf_)
				{
					try { jobOwner = ownerOf_(job); }
					catch (...)
					{
						static std::atomic<uint64_t> s_ownerFaults{ 0 };
						const uint64_t n = s_ownerFaults.fetch_add(1, std::memory_order_relaxed) + 1;
						if (n <= 3u || (n & 255u) == 0u)
							try { DebugLog::Log("EarlyUploadWorkerQueue: ownerOf threw (#%llu)", static_cast<unsigned long long>(n)); } catch (...) {}
					}
				}
				activeOwner_ = jobOwner;
				busy_ = true;
				lk.unlock();
				if (runJob_)
				{
					try { runJob_(job); }
					catch (const std::exception& e)
					{
						static std::atomic<uint64_t> s_runFaults{ 0 };
						const uint64_t n = s_runFaults.fetch_add(1, std::memory_order_relaxed) + 1;
						if (n <= 3u || (n & 255u) == 0u)
							try { DebugLog::Log("EarlyUploadWorkerQueue: runJob threw (#%llu): %s", static_cast<unsigned long long>(n), e.what() ? e.what() : ""); } catch (...) {}
					}
					catch (...)
					{
						static std::atomic<uint64_t> s_runFaults{ 0 };
						const uint64_t n = s_runFaults.fetch_add(1, std::memory_order_relaxed) + 1;
						if (n <= 3u || (n & 255u) == 0u)
							try { DebugLog::Log("EarlyUploadWorkerQueue: runJob threw unknown exception (#%llu)", static_cast<unsigned long long>(n)); } catch (...) {}
					}
				}
				job = JobT{};
				lk.lock();
				activeOwner_ = nullptr;
				busy_ = false;
				idleCv_.notify_all();
			}
		}

		OwnerOfFn ownerOf_;
		RunJobFn runJob_;
		CancelJobFn cancelJob_;
		void (*pinModuleOnDetach_)() = nullptr;

		mutable std::mutex mu_;
		std::condition_variable workCv_;
		std::condition_variable idleCv_;
		std::deque<JobT> queue_;
		const void* activeOwner_ = nullptr;
		std::thread thread_;
		std::thread::id workerTid_{};
		uint64_t spawnCount_ = 0;
		bool busy_ = false;
		bool running_ = false;
		bool stopping_ = false;
	};
}
