// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

struct VpvAnalysisLumaSource;

namespace VpLaneProducts
{
	class HalfLumaPool
	{
	public:
		HalfLumaPool() = default;
		~HalfLumaPool();
		HalfLumaPool(const HalfLumaPool&) = delete;
		HalfLumaPool& operator=(const HalfLumaPool&) = delete;
		void Start(int workers = 2);
		void Stop();
		void Run(int totalRows, const std::function<void(int, int)>& fn);
		bool Active() const;

	private:
		std::mutex mutex_;
		std::condition_variable workCv_;
		std::condition_variable doneCv_;
		std::vector<std::thread> threads_;
		const std::function<void(int, int)>* fn_ = nullptr;
		int totalRows_ = 0;
		int totalWorkers_ = 1;
		int workerCount_ = 0;
		int activeCallbacks_ = 0;
		uint64_t generation_ = 0;
		int remaining_ = 0;
		uint64_t claimedMask_ = 0;
		bool stop_ = false;
	};

	bool ComputeEngine8Half(const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& halfW, int& halfH, HalfLumaPool* pool = nullptr); // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
	bool ComputeEngine8HalfForFrame(uint64_t seq, const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& halfW, int& halfH, HalfLumaPool* pool = nullptr); // PRECISION-OK NVOF-8BIT: counted P1 owner 8-bit half-luma variant
}
