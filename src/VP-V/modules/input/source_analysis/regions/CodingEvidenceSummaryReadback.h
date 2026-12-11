// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// input.source_analysis/regions: the NON-BLOCKING readback of the fused P16 coding-evidence grids (u6 re_p16_block, u7 re_p16_period)
// and their ONE CPU reduction (CodingEvidence::ReduceGpuBlocks) into CodingEvidence::SummaryRegistry (FP3, P15 shared product).
// Render thread only. It owns no GPU product: it copies the two rgba32f grids of a frame into staging right after the pass that wrote
// them (the copy is ordered on the same queue, so the P16 ring slot cannot be overwritten first), polls without waiting, maps without
// waiting and reduces. Two LedDrive::NativeCopyReadbackDevice + two VpLaneProducts::ReadbackRing (LaneReadback.h): no new mechanism.
//
// Runs only when the P16 GPU pass runs (RegionStatsKernel P16 demand) AND a P15 / P15c node is in the lane graph
// (RegionStatsKernel::SetSummaryDemand, set by the dispatcher). Otherwise nothing is allocated and nothing is submitted.
//
// Visible, never silent: a frame whose copy could not be made, failed, or fell more than the ring depth behind is MARKED MISSING in the
// registry (counted here) so the P15 producer writes an Unknown record and shows "frame pattern: coding evidence late N".
// Staging VRAM: Slots() frames x 2 grids x (default + staging) x gridW x gridH x 16 B (about 4 MB at a 120 x 68 grid), only while demanded.
// C++17 (libplacebo, D3D11 through NativeCopyReadback).

#include <VP-V/modules/drive/led_measure/NativeCopyReadback.h>
#include <VP-V/modules/input/source_analysis/lane/LaneReadback.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace VpUnit
{
namespace CodingEvidence
{
	struct SummaryReadbackCounters
	{
		uint64_t submitted = 0;          // frames whose two grids were copied into staging
		uint64_t published = 0;          // summaries published into the registry
		uint64_t missingNoStaging = 0;   // no free staging slot / copy not issued: marked missing
		uint64_t missingFailed = 0;      // the device reported a copy or map failure: marked missing
		uint64_t missingLate = 0;        // fell more than Slots() frames behind: marked missing
		uint64_t missingInvalid = 0;     // the reduction found no picture (hash 0) or the grid size changed: marked missing
		uint64_t droppedCleared = 0;     // the host was cleared (discontinuity / teardown) while in flight: dropped, not published
	};

	class SummaryReadback
	{
	public:
		// One staging slot per frame of the P16 ring window (history + current + ahead ceiling): by construction a frame the P16 ring can
		// still hold always finds a free slot. The same number is the consumers' late bound (WaitFrames).
		static size_t Slots() { return SummaryRegistry::CapacityPerHost(); }
		// A summary absent while the registry's newest seq is WaitFrames() ahead of it will never come: it is late.
		static size_t WaitFrames() { return Slots(); }

		SummaryReadback();
		~SummaryReadback();
		SummaryReadback(const SummaryReadback&) = delete;
		SummaryReadback& operator=(const SummaryReadback&) = delete;

		// (Re)creates the staging for a gridW x gridH P16 grid; true when ready. Idempotent for the same gpu and grid.
		bool Prepare(pl_gpu gpu, int gridW, int gridH);
		bool Active() const { return blockDev_ != nullptr && periodDev_ != nullptr && blockDev_->Active() && periodDev_->Active(); }
		// Copies `out`'s two grids into staging (non-blocking). A frame it cannot copy is marked missing in the registry.
		void Submit(const void* host, const GpuBlockOutput& out);
		// Polls, maps what is ready without waiting, reduces and publishes; marks frames that fell behind missing.
		void Poll(const void* host);
		// Frees the staging (gpu alive). Withdraws the host's active flag.
		void Release(const void* host);
		// Dead device: forgets the staging without any libplacebo / D3D call (the resources are leaked on purpose, like RegionStatsKernel::Abandon).
		void Abandon();
		uint64_t AllocatedBytes() const;
		const SummaryReadbackCounters& Counters() const { return counters_; }
		size_t PendingCount() const { return pending_.size(); }

	private:
		struct Pending
		{
			GpuBlockOutput meta;       // dims, rect, sourceBits, epoch; the texture handles are NOT used after Submit
			uint64_t generation = 0;   // SummaryRegistry generation at Submit
			bool expectForensic = false;
			bool haveBlock = false, havePeriod = false, haveForensic = false;
			std::vector<float> block, period, forensic;
		};

		// A cleared host (discontinuity, teardown, graph rebuild) starts a new era: in-flight frames are dropped, the rings are emptied and
		// the newest-seq memory is forgotten (seq numbering may restart), so a stale high seq never makes the new era's frames late.
		void SyncGeneration(const void* host);
		void MarkMissing(const void* host, const Pending& p);
		void MarkMissingSeq(const void* host, uint64_t seq, uint64_t epoch, int sourceBits);
		void Finish(const void* host, Pending& p);

		pl_gpu gpu_ = nullptr;
		int gridW_ = 0, gridH_ = 0;
		std::unique_ptr<LedDrive::NativeCopyReadbackDevice> blockDev_, periodDev_, forensicDev_;
		std::unique_ptr<VpLaneProducts::ReadbackRing> blockRing_, periodRing_, forensicRing_;
		pl_tex currentBlock_ = nullptr, currentPeriod_ = nullptr, currentForensic_ = nullptr;   // the resolvers' answer during one Submit
		std::vector<Pending> pending_;                               // ascending seq (submit order)
		uint64_t newestSubmitted_ = 0;
		uint64_t lastEpoch_ = 0;
		uint64_t generation_ = 0;
		bool haveGeneration_ = false;
		bool haveEpoch_ = false;
		bool anySubmitted_ = false;
		SummaryReadbackCounters counters_;
	};
}
}
