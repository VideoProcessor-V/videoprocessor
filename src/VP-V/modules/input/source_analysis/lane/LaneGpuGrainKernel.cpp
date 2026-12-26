// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/repair/grain_split/GrainNodeGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>

namespace VpLaneProducts
{
	GrainSplit::Gpu::StorageChoice GrainSplitKernel::Choice() const
	{
		// The plane is an R16 unorm texture: only its type matters to ChooseStorage.
		pl_fmt_t fmt{};
		fmt.type = PL_FMT_UNORM;
		return GrainSplit::Gpu::ChooseStorage(m_requested, &fmt, CodeUnit());
	}

	VpSkeleton::ProductTexLayout GrainSplitKernel::Layout(VpSkeleton::Dims dims) const
	{
		GrainSplit::GrainDesc desc;
		desc.w = int(dims.width);
		desc.h = int(dims.height);
		const double scale = GrainSplit::Gpu::LumaSplitScaleForHeight(desc.h);
		desc.B = GrainSplit::Gpu::BlockFor(scale);
		desc.scale = scale;
		desc.codeUnit = CodeUnit();
		desc.component = 0;
		pl_fmt_t fmt{};
		fmt.type = PL_FMT_UNORM;
		return GrainSplit::Gpu::ChooseNodeLayout(m_requested, &fmt, CodeUnit(), desc).layout;
	}

	bool GrainSplitKernel::Prepare(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims)
	{
		(void)dispatch;
		(void)dims;
		m_error.clear();
		return gpu != nullptr;
	}

	bool GrainSplitKernel::WarmUp(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims,
		const WarmUpScratch& scratch, std::string& error)
	{
		if (dims.width == 0 || dims.height == 0)
		{
			error = "grain split warm-up: empty dimensions";
			return false;
		}
		const GrainSplit::Gpu::StorageChoice choice = Choice();
		const bool compact = choice.storage == GrainSplit::Storage::Compact;
		GrainSplit::Gpu::WarmUpTextures wt;
		wt.src = scratch.tapB;
		wt.tmp = scratch.rg32f[0];
		wt.low = scratch.rg32f[1];
		wt.part = scratch.rgba32f[0];
		wt.quiet = scratch.rgba32f[1];
		wt.level = scratch.rgba32f[2];
		wt.blocks = scratch.rgba32f[3];
		if (compact)
		{
			wt.outA = scratch.rg16f;
			wt.outB = scratch.rg16;
		}
		else
			wt.outFull = scratch.rgba32f[4];
		const int h = int(dims.height);
		const double scale = GrainSplit::Gpu::LumaSplitScaleForHeight(h);
		const int B = GrainSplit::Gpu::BlockFor(scale);
		GrainSplit::Params law = GrainSplit::DefaultParams();
		law.sourceBits = SourceBits();
		return GrainSplit::Gpu::WarmUpLaneShaders(gpu, dispatch, int(dims.width), h, 0, CodeUnit(),
			scale, B, law, choice.storage, wt, error);
	}

	bool GrainSplitKernel::Step(KernelContext& c, uint32_t step)
	{
		GrainSplit::Gpu::Splitter& sp = c.live ? m_live : m_lane;
		const GrainSplit::Gpu::StorageChoice choice = Choice();
		const bool compact = choice.storage == GrainSplit::Storage::Compact;
		const size_t need = compact ? 3 : 2;
		if (!c.extended || c.outCount < need)
		{
			m_error = c.error = "grain split kernel: no extended plane or output textures";
			return false;
		}
		GrainSplit::Gpu::Options opt;
		opt.storage = choice.storage;
		opt.arena = nullptr;
		opt.seq = c.seq;
		opt.timer = c.timer;
		opt.targets.split = c.out[0];
		if (compact)
		{
			opt.targets.splitB = c.out[1];
			opt.targets.blocks = c.out[2];
		}
		else
			opt.targets.blocks = c.out[1];
		const int h = int(c.dims.height);
		const double scale = GrainSplit::Gpu::LumaSplitScaleForHeight(h);
		const int B = GrainSplit::Gpu::BlockFor(scale);
		GrainSplit::Params law = GrainSplit::DefaultParams();
		law.sourceBits = SourceBits();
		if (!sp.Step(c.gpu, c.dispatch, c.extended, 0, CodeUnit(), scale, B, law, opt, step))
		{
			m_error = c.error = sp.LastError();
			return false;
		}
		// W23-SK-H1: record actual allocated working bytes for whichever splitter ran at c.dims.
		const uint64_t one = GrainSplit::Gpu::WorkingBytes(int(c.dims.width), int(c.dims.height), B, GrainSplit::Params().subBlocks);
		if (c.live)
		{
			m_liveAllocDims = c.dims;
			m_liveAllocBytes = one;
		}
		else
		{
			m_laneAllocDims = c.dims;
			m_laneAllocBytes = one;
		}
		return true;
	}

	uint64_t GrainSplitKernel::PrivateBytes(VpSkeleton::Dims dims, bool laneForm) const
	{
		// Unit 5: the Splitter's four private intermediates, from the same shapes as Splitter::ArenaRequests (tmp + low
		// half-size rg32f, the rgba32f `part` partial sums of the grain level pass, the rgba32f block grid `quiet`); the product
		// textures are the slot's, not private. Step() runs with GrainSplit::Params(), so sub = its subBlocks.
		const int B = GrainSplit::Gpu::BlockFor(GrainSplit::Gpu::LumaSplitScaleForHeight(int(dims.height)));
		const uint64_t one = GrainSplit::Gpu::WorkingBytes(int(dims.width), int(dims.height), B, GrainSplit::Params().subBlocks);
		return laneForm ? 2u * one : one;
	}

	uint64_t GrainSplitKernel::ActualPrivateBytes(VpSkeleton::Dims dims) const
	{
		uint64_t held = 0;
		if (m_laneAllocBytes != 0 && m_laneAllocDims.width == dims.width && m_laneAllocDims.height == dims.height)
			held += m_laneAllocBytes;
		if (m_liveAllocBytes != 0 && m_liveAllocDims.width == dims.width && m_liveAllocDims.height == dims.height)
			held += m_liveAllocBytes;
		return held;
	}

	void GrainSplitKernel::Release(pl_gpu gpu)
	{
		m_lane.Release(gpu);
		m_live.Release(gpu);
		m_laneAllocDims = VpSkeleton::Dims{ 0, 0 };
		m_liveAllocDims = VpSkeleton::Dims{ 0, 0 };
		m_laneAllocBytes = 0;
		m_liveAllocBytes = 0;
	}

	void GrainSplitKernel::Abandon()
	{
		Release(nullptr);
	}

	bool GrainSplitKernel::BuildFrame(const GpuProductTextures& set, bool ring, int index, uint64_t seq,
		VpSkeleton::Dims dims, GrainSplit::Gpu::Frame* out) const
	{
		if (!out || index < 0 || dims.width == 0 || dims.height == 0)
			return false;
		const GrainSplit::Storage storage = Granted();
		const bool compact = storage == GrainSplit::Storage::Compact;
		const size_t idx = static_cast<size_t>(index);
		const pl_tex split = ring ? set.Ring(idx, 0) : set.Live(idx, 0);
		const pl_tex splitB = compact ? (ring ? set.Ring(idx, 1) : set.Live(idx, 1)) : nullptr;
		const pl_tex blocks = ring ? set.Ring(idx, compact ? 2u : 1u) : set.Live(idx, compact ? 2u : 1u);
		if (!split || !blocks || (compact && !splitB))
			return false;
		const int w = static_cast<int>(dims.width);
		const int h = static_cast<int>(dims.height);
		const double scale = GrainSplit::Gpu::LumaSplitScaleForHeight(h);
		const int B = GrainSplit::Gpu::BlockFor(scale);
		GrainSplit::Gpu::Frame f;
		f.split = split;
		f.splitB = splitB;
		f.blocks = blocks;
		f.w = w;
		f.h = h;
		f.bw = blocks->params.w;
		f.bh = blocks->params.h;
		f.B = B;
		f.scale = scale;
		f.codeUnit = CodeUnit();
		f.component = 0;
		f.storage = storage;
		f.seq = seq;
		f.version = GrainSplit::kUnitVersion;
		// E3a: the lane split is computed on the whole plane (never clamped to P13's active rect): its Frame::active stays
		// zeros (= full plane), so CheckFit refuses it for any reader that expects a cropped split.
		f.active = GrainSplit::Gpu::ActiveRect{};
		*out = f;
		return true;
	}

	std::vector<FallbackCatalog::Decision> GrainSplitKernel::Fallbacks() const
	{
		std::vector<FallbackCatalog::Decision> d;
		d.push_back(GrainSplit::Gpu::StorageFallback(Choice()));
		// One entry (the consumer lists every engaged decision): engaged if either form declined Unit-6, with its reason.
		d.push_back(m_lane.Unit6Note().empty() ? m_live.Unit6Decision() : m_lane.Unit6Decision());
		return d;
	}
}
