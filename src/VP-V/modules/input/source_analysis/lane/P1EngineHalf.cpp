// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 15b A6: P1 lane owner 8-bit NVOF engine half-luma variant and persistent row pool
// (moved from MotionAheadProducer.cpp; preserves W23-REG-H1 and W23-NEON-L3 inline-finish on Stop()).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/input/source_analysis/lane/P1EngineHalf.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>

#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>

#include <algorithm>
#include <cstring>

namespace VpLaneProducts
{
	HalfLumaPool::~HalfLumaPool() { Stop(); }
	bool HalfLumaPool::Active() const { return !threads_.empty(); }

	void HalfLumaPool::Start(int workers)
	{
		Stop();
		if (workers <= 0)
			return;
		// W23-REG-H1: cap workers to <= 63 so bitmask (1ull << workerIdx) covers every worker safely.
		if (workers > 63)
			workers = 63;
		std::lock_guard<std::mutex> lock(mutex_);
		stop_ = false;
		workerCount_ = workers;
		totalWorkers_ = workers + 1;
		for (int i = 0; i < workers; ++i)
		{
			const int workerIdx = i + 1;
			threads_.emplace_back([this, workerIdx] {
				uint64_t seen = 0;
				for (;;)
				{
					const std::function<void(int, int)>* fn = nullptr;
					int rows = 0;
					int total = 1;
					{
						std::unique_lock<std::mutex> lk(mutex_);
						workCv_.wait(lk, [this, seen] { return stop_ || generation_ != seen; });
						if (stop_)
						{
							if (generation_ != seen && remaining_ > 0)
								--remaining_;
							if (remaining_ == 0 || activeCallbacks_ == 0)
								doneCv_.notify_all();
							return;
						}
						seen = generation_;
						fn = fn_;
						rows = totalRows_;
						total = totalWorkers_;
						if (workerIdx < 64)
							claimedMask_ |= (1ull << workerIdx);
						++activeCallbacks_;
					}
					if (fn && rows > 0)
					{
						const int chunk = (rows + total - 1) / total;
						const int fromY = (std::min)(rows, workerIdx * chunk);
						const int toY = (std::min)(rows, (workerIdx + 1) * chunk);
						if (fromY < toY)
							(*fn)(fromY, toY);
					}
					std::lock_guard<std::mutex> lk(mutex_);
					if (activeCallbacks_ > 0)
						--activeCallbacks_;
					if (remaining_ > 0)
						--remaining_;
					if (remaining_ == 0 || (stop_ && activeCallbacks_ == 0))
						doneCv_.notify_all();
				}
			});
		}
	}

	void HalfLumaPool::Stop()
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			stop_ = true;
		}
		workCv_.notify_all();
		doneCv_.notify_all();
		for (std::thread& t : threads_)
			if (t.joinable()) t.join();
		threads_.clear();
		{
			std::lock_guard<std::mutex> lock(mutex_);
			fn_ = nullptr;
			remaining_ = 0;
			activeCallbacks_ = 0;
			workerCount_ = 0;
			totalWorkers_ = 1;
		}
		doneCv_.notify_all();
	}

	void HalfLumaPool::Run(int totalRows, const std::function<void(int, int)>& fn)
	{
		if (totalRows < 256)
		{
			fn(0, totalRows);
			return;
		}
		int total = 1;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (stop_ || workerCount_ <= 0)
			{
				total = 0;
			}
			else
			{
				fn_ = &fn;
				totalRows_ = totalRows;
				remaining_ = workerCount_;
				claimedMask_ = 1ull;   // caller runs slice 0
				total = totalWorkers_;
				++generation_;
			}
		}
		if (total <= 0)
		{
			fn(0, totalRows);
			return;
		}
		workCv_.notify_all();
		const int chunk = (totalRows + total - 1) / total;
		fn(0, (std::min)(totalRows, chunk));
		uint64_t claimed = 0;
		bool interrupted = false;
		{
			std::unique_lock<std::mutex> lock(mutex_);
			doneCv_.wait(lock, [this] { return (remaining_ == 0 || stop_) && activeCallbacks_ == 0; });
			// W23-REG-H1: exiting workers decrement remaining_ to 0 on stop_ without claiming their slice,
			// so always check claimedMask_ whenever stop_ is true (claimed slices are skipped in O(1)).
			interrupted = stop_;
			claimed = claimedMask_;
			fn_ = nullptr;
		}
		// W23-NEON-L3: if Stop() interrupted Run() before some workers claimed their slice, finish
		// the unstarted row slices inline on the caller thread so ComputeEngine8Half never returns a partial buffer.
		if (interrupted)
		{
			for (int workerIdx = 1; workerIdx < total; ++workerIdx)
			{
				if (workerIdx < 64 && (claimed & (1ull << workerIdx)) != 0)
					continue;
				const int fromY = (std::min)(totalRows, workerIdx * chunk);
				const int toY = (std::min)(totalRows, (workerIdx + 1) * chunk);
				if (fromY < toY)
					fn(fromY, toY);
			}
		}
	}

	bool ComputeEngine8Half(const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& halfW, int& halfH, HalfLumaPool* pool) // PRECISION-OK NVOF-8BIT: NVOF optical-flow 8-bit luma input contract
	{
		if (!source.IsValid()) return false;
		const int w = source.width, h = source.height;
		halfW = (w + 1) / 2;
		halfH = (h + 1) / 2;
		out.resize(static_cast<size_t>(halfW) * halfH);
		// A row of 10-bit luma codes: the frame's shared luma plane first (every format, RGB and full range included: the
		// shared decoder's mapped codes are the lane's P1 codes); where the plane is not attached, a limited-range YCbCr
		// capture format is read directly (P010 / P210 planes, v210, UYVY / HDYC: the same codes as the shared decode), and
		// everything else - RGB, full-range YCbCr - goes through the one sampler (Sample().luma), never a private luma law.
		const AnalysisLumaFormat format = source.format;
		const VideoFrameEncoding encoding = source.encoding;
		const bool fullRangeYuv = source.fullRangeYuv;
		const bool planar16 = !fullRangeYuv && encoding != Vpv::FileEncoding::kNv12 && (format == AnalysisLumaFormat::P010 || format == AnalysisLumaFormat::P210) && source.LumaPlaneRow(0) != nullptr;
		const bool yuv422 = !fullRangeYuv && format == AnalysisLumaFormat::NativeYuv422;
		auto decodeRow = [&](int y, uint16_t* codes) {
			if (const uint16_t* shared = source.SharedLumaRow(y))
			{
				std::memcpy(codes, shared, static_cast<size_t>(w) * sizeof(uint16_t));
				return;
			}
			const uint8_t* row = source.data + static_cast<size_t>(y) * source.rowBytes;
			if (planar16)
			{
				const uint16_t* words = reinterpret_cast<const uint16_t*>(row);
				for (int x = 0; x < w; ++x) codes[x] = static_cast<uint16_t>(words[x] >> 6); // PRECISION-OK NVOF-8BIT: P010/P210 10-bit code extraction (U3 owner)
				return;
			}
			if (yuv422 && encoding == VideoFrameEncoding::V210)
			{
				// Six pixels per 16 bytes: Y0 = w0>>10, Y1 = w1, Y2 = w1>>20, Y3 = w2>>10, Y4 = w3, Y5 = w3>>20.
				for (int x = 0; x < w; x += 6)
				{
					uint32_t word[4];
					std::memcpy(word, row + static_cast<size_t>(x / 6) * 16, 16);
					const uint16_t y6[6] = {
						static_cast<uint16_t>((word[0] >> 10) & 0x3ff), static_cast<uint16_t>(word[1] & 0x3ff),
						static_cast<uint16_t>((word[1] >> 20) & 0x3ff), static_cast<uint16_t>((word[2] >> 10) & 0x3ff),
						static_cast<uint16_t>(word[3] & 0x3ff), static_cast<uint16_t>((word[3] >> 20) & 0x3ff) };
					for (int k = 0; k < 6 && x + k < w; ++k) codes[x + k] = y6[k];
				}
				return;
			}
			if (yuv422)   // UYVY / HDYC, 8-bit
			{
				for (int x = 0; x < w; ++x) codes[x] = static_cast<uint16_t>(row[static_cast<size_t>(x / 2) * 4 + ((x & 1) ? 3 : 1)] << 2);
				return;
			}
			if (source.SampleLumaRow(0, y, w, codes)) return;   // the sampler's row form (what DecodeSharedLuma uses)
			AnalysisLumaSample sample;   // RGB, full-range YCbCr, anything else: the one sampler (the shared decoder's law)
			for (int x = 0; x < w; ++x)
				codes[x] = source.Sample(x, y, sample) ? sample.luma : 0;
		};
		// Rows in parallel (4K RGB at 60 frames: several ms per frame on one core).
		auto rows = [&](int fromY, int toY) {
			if (planar16)
			{
				// R6 (0a): fused bit-identical planar-16 (P010/P210) 2x2 decimation (zero intermediate row copies).
				for (int y = fromY; y < toY; ++y)
				{
					const uint16_t* row0 = reinterpret_cast<const uint16_t*>(source.data + static_cast<size_t>(VpUnit::HalfLuma::Tap0(y, h)) * source.rowBytes);
					const uint16_t* row1 = reinterpret_cast<const uint16_t*>(source.data + static_cast<size_t>(VpUnit::HalfLuma::Tap1(y, h)) * source.rowBytes);
					VpUnit::HalfLuma::FusedPlanar16HalfLuma8Row(row0, row1, w, halfW, &out[static_cast<size_t>(y) * halfW]);
				}
				return;
			}
			std::vector<uint16_t> r0(static_cast<size_t>(w)), r1(static_cast<size_t>(w));
			for (int y = fromY; y < toY; ++y)
			{
				decodeRow(VpUnit::HalfLuma::Tap0(y, h), r0.data());
				decodeRow(VpUnit::HalfLuma::Tap1(y, h), r1.data());
				uint8_t* dst = &out[static_cast<size_t>(y) * halfW];
				for (int x = 0; x < halfW; ++x)
				{
					// The 2x2 box of the shared half-luma unit (VpUnit::HalfLuma, U3) with its engine-view finish.
					const int x0 = VpUnit::HalfLuma::Tap0(x, w), x1 = VpUnit::HalfLuma::Tap1(x, w);
					dst[x] = VpUnit::HalfLuma::FinishEngine8(VpUnit::HalfLuma::Box4(r0[x0], r0[x1], r1[x0], r1[x1]));   // the mean code / 4
				}
			}
		};
		if (pool && pool->Active())
		{
			pool->Run(halfH, rows);
			return true;
		}
		const unsigned cores = (std::max)(1u, std::thread::hardware_concurrency());
		const int threads = halfH >= 256 ? static_cast<int>((std::min)(4u, (std::max)(1u, cores / 2))) : 1;
		if (threads <= 1)
			rows(0, halfH);
		else
		{
			std::vector<std::thread> poolThreads;
			const int chunk = (halfH + threads - 1) / threads;
			for (int t = 1; t < threads; ++t)
				poolThreads.emplace_back(rows, (std::min)(halfH, t * chunk), (std::min)(halfH, (t + 1) * chunk));
			rows(0, (std::min)(halfH, chunk));
			for (std::thread& th : poolThreads) th.join();
		}
		return true;
	}

	bool ComputeEngine8HalfForFrame(uint64_t seq, const VpvAnalysisLumaSource& source, std::vector<uint8_t>& out, int& halfW, int& halfH, HalfLumaPool* pool) // PRECISION-OK NVOF-8BIT: counted P1 owner 8-bit half-luma variant
	{
		if (!ComputeEngine8Half(source, out, halfW, halfH, pool))
			return false;
		VPV_COMPUTE_ONCE_AT("U3", seq, ::ComputeOnce::Variant(source.width, source.height));
		return true;
	}
}
