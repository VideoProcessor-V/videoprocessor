// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// 70b G2: the GPU kernel of lane product P10 (grain split) for the skeleton's render-thread dispatcher
// (SkeletonGpuDispatcher). The dispatcher puts the tap bands and the extend pass in front (StepsFor); this kernel's seven
// steps are GrainSplit::Gpu::Splitter::Step(0..6) (unit 5: half, low down, stats per chunk, reduce, level, neighbourhood minimum, Wiener share) on the
// EXTENDED tap plane: component 0, codeUnit 64 / 65535 (a texel is code * 64 / 65535), B = RegionEvidence::BlockSizeFor(h),
// scale B / 16 (the law of RegionEvidence.h). The same steps run for the lane form (one per chunk) and the live form (all
// at once), so lane == live by construction. Two Splitters (lane, live): their private intermediates survive across the
// lane job's gaps and a live fill never clobbers a lane job in flight.

#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>

namespace VpLaneProducts
{
	class GrainSplitKernel : public IProductKernel
	{
	public:
		// `requested`: the either/or setting grain_split_storage (default compact since v3, refs/116 D2).
		// The no-argument form stays Full (tests lay out Full slots); production passes the setting (SkeletonModule).
		explicit GrainSplitKernel(GrainSplit::Storage requested = GrainSplit::Storage::Full) : m_requested(requested) {}

		VpSkeleton::ProductId Product() const override { return VpSkeleton::kP10GrainSplit; }
		VpSkeleton::ProductTexLayout Layout(VpSkeleton::Dims dims) const override;
		uint32_t Steps(VpSkeleton::Dims) const override { return GrainSplit::Gpu::Splitter::StepCount(); }
		bool NeedsTap() const override { return true; }
		bool Prepare(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims) override;
		bool WarmUp(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims,
			const WarmUpScratch& scratch, std::string& error) override;
		bool Step(KernelContext& c, uint32_t step) override;
		void Release(pl_gpu gpu) override;
		void Abandon() override;
		std::string LastError() const override { return m_error; }
		// Working set of one Splitter (the arena-free layout, unit 5): GrainSplit::Gpu::WorkingBytes = two half-size rg32f
		// planes, the rgba32f `part` partial sums and the block grid, the same for both layouts; the lane form counts two
		// Splitters (lane + live).
		uint64_t PrivateBytes(VpSkeleton::Dims dims, bool laneForm) const override;
		uint64_t ActualPrivateBytes(VpSkeleton::Dims dims) const override;
		std::vector<FallbackCatalog::Decision> Fallbacks() const override;

		// The storage the layout really uses (a refused Compact is Full, shown through Fallbacks()).
		GrainSplit::Storage Granted() const { return Choice().storage; }
		// The last Frame the lane / live form produced (valid after its last step, 6 under unit 5; reset when a run fails).
		const GrainSplit::Gpu::Frame& LastFrame(bool live) const { return live ? m_live.Out() : m_lane.Out(); }
		// The STATS variant of the last step 0 of the lane / live form (test/diagnostic engagement query).
		GrainSplit::Gpu::StatsPath LastStatsPath(bool live) const { return live ? m_live.LastStatsPath() : m_lane.LastStatsPath(); }

		// The plane the kernel reads: R16 unorm, codeUnit 64 / 65535 (the tap law).
		static double CodeUnit() { return 64.0 / 65535.0; }
		static int SourceBits() { return GrainSplit::DefaultParams().sourceBits; }
		// G1: wrap a published lane/live slot of `set` as a GrainSplit::Gpu::Frame for unified Acquire (Full & Compact).
		bool BuildFrame(const GpuProductTextures& set, bool ring, int index, uint64_t seq, VpSkeleton::Dims dims,
			GrainSplit::Gpu::Frame* out) const;

	private:
		GrainSplit::Gpu::StorageChoice Choice() const;
		GrainSplit::Storage m_requested;
		GrainSplit::Gpu::Splitter m_lane, m_live;
		VpSkeleton::Dims m_laneAllocDims{ 0, 0 };
		VpSkeleton::Dims m_liveAllocDims{ 0, 0 };
		uint64_t m_laneAllocBytes = 0;
		uint64_t m_liveAllocBytes = 0;
		std::string m_error;
	};
}
