// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Shared GPU test helper rig that publishes exact GrainSplit::Compute P11 (kP11RegionBlockStats: re_s2 + re_s4)
// and optional post-rebase/active-picture P10 (kP10GrainSplit) products on a SkeletonMemo for TextureRestore GPU tests.
#pragma once

#include "CppUnitTest.h"
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/GrainNode.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/tests/support/TextureRestoreModel.h>

#include <libplacebo/gpu.h>

#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace VpvTestSupport
{
	struct P11MemoRig
	{
		struct Slot
		{
			uint64_t seq = 0;
			int gw = 0, gh = 0;
			pl_tex s2 = nullptr;
			pl_tex s4 = nullptr;
		};
		struct P10Slot
		{
			uint64_t seq = 0;
			GrainSplit::Gpu::Frame frame;
			pl_tex split = nullptr;
			pl_tex blocks = nullptr;
		};
		pl_gpu gpu = nullptr;
		Vpv::Skeleton::OwnerGpuDevice ownerDev;
		VpSkeleton::SkeletonMemo memo;
		std::vector<Slot> slots;
		std::vector<std::shared_ptr<P10Slot>> p10Slots;
		int hostTag = 0;
		bool p10Registered = false;

		explicit P11MemoRig(pl_gpu g) : gpu(g), ownerDev(g)
		{
			using namespace Microsoft::VisualStudio::CppUnitTestFramework;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 28);
			memo.SetGpuDevice(&ownerDev);
			VpSkeleton::OwnerFill fill;
			fill.view = true;
			fill.frameScoped = true;
			fill.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				for (size_t i = slots.size(); i > 0; --i)
				{
					const Slot& sl = slots[i - 1];
					if (sl.seq == req.seq)
					{
						out.gpu.resource = const_cast<void*>(static_cast<const void*>(sl.s2));
						out.gpu.view = const_cast<void*>(static_cast<const void*>(sl.s4));
						out.gpu.width = static_cast<uint32_t>(sl.gw);
						out.gpu.height = static_cast<uint32_t>(sl.gh);
						out.gpu.bytes = 0;
						return true;
					}
				}
				return false;
			};
			const auto reg = memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(fill));
			Assert::IsTrue(reg == VpSkeleton::SkeletonMemo::Registration::Registered, L"P11MemoRig owner fill registration");
		}

		~P11MemoRig()
		{
			memo.ReleaseGpuSpots();
			ownerDev.Release();
			for (Slot& sl : slots)
			{
				if (sl.s2) VpLaneProducts::ForgetP11SlotBandsForTest(sl.s2);
				if (gpu && sl.s2) pl_tex_destroy(gpu, &sl.s2);
				if (gpu && sl.s4) pl_tex_destroy(gpu, &sl.s4);
			}
			for (auto& sl : p10Slots)
			{
				if (gpu && sl->split) pl_tex_destroy(gpu, &sl->split);
				if (gpu && sl->blocks) pl_tex_destroy(gpu, &sl->blocks);
			}
		}
		P11MemoRig(const P11MemoRig&) = delete;
		P11MemoRig& operator=(const P11MemoRig&) = delete;

		void Offer(uint64_t seq, const TextureRestoreModel::Image& img, bool withS4 = true)
		{
			using namespace Microsoft::VisualStudio::CppUnitTestFramework;
			const int p11B = RegionEvidence::BlockSizeFor(img.h);
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(img.w, img.h, p11B);
			const size_t nb = g.Count();
			GrainSplit::Plane pl(img.w, img.h);
			for (int y = 0; y < img.h; ++y)
				for (int x = 0; x < img.w; ++x)
					pl.at(x, y) = img.at(x, y);
			const GrainSplit::Split sp = GrainSplit::Compute(pl, TextureRestore::Scale(img.h), p11B, GrainSplit::Params());
			std::vector<float> s2Buf(nb * 4u, 0.0f), s4Buf(nb * 4u, 0.0f);
			for (size_t i = 0; i < nb; ++i)
			{
				s2Buf[i * 4u + 0u] = static_cast<float>(sp.e1[i]);
				s2Buf[i * 4u + 1u] = static_cast<float>(sp.e2[i]);
				s2Buf[i * 4u + 2u] = static_cast<float>(sp.e3[i]);
				s4Buf[i * 4u + 0u] = 1.0f;
				s4Buf[i * 4u + 2u] = 1.0f;
				s4Buf[i * 4u + 3u] = static_cast<float>(sp.N[i]);
			}
			pl_tex_params tp{};
			tp.w = g.gw; tp.h = g.gh; tp.format = pl_find_named_fmt(gpu, "rgba32f"); tp.sampleable = true;
			tp.initial_data = s2Buf.data();
			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (g && t) pl_tex_destroy(g, &t); }
				pl_tex Release() { pl_tex out = t; t = nullptr; return out; }
				ScopedTex(const ScopedTex&) = delete;
				ScopedTex& operator=(const ScopedTex&) = delete;
			};
			ScopedTex s2Guard{ gpu, pl_tex_create(gpu, &tp) };
			ScopedTex s4Guard{ gpu, nullptr };
			if (withS4)
			{
				tp.initial_data = s4Buf.data();
				s4Guard.t = pl_tex_create(gpu, &tp);
			}
			Assert::IsTrue(s2Guard.t != nullptr && (!withS4 || s4Guard.t != nullptr), L"P11MemoRig texture upload");
			VpLaneProducts::RecordP11SlotBandsForTest(s2Guard.t, true);
			slots.push_back(Slot{ seq, g.gw, g.gh, s2Guard.t, s4Guard.t });
			s2Guard.Release();
			s4Guard.Release();
		}

		// Publishes a live GPU P10 (kP10GrainSplit) computed on `tex` with optional active rect [ax0, ay0, ax1, ay1)
		// for cropped (letterbox/pillarbox) and rebased TextureRestore GPU tests (B7 M-2 / RP-04).
		void OfferP10(pl_dispatch dispatch, uint64_t seq, pl_tex tex, double codeUnit, double scale = 1.0,
			int activeX0 = 0, int activeY0 = 0, int activeX1 = 0, int activeY1 = 0)
		{
			using namespace Microsoft::VisualStudio::CppUnitTestFramework;
			if (!p10Registered)
			{
				VpSkeleton::OwnerFill fill;
				fill.view = true;
				fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
				fill.frameScoped = true;
				fill.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					for (size_t i = p10Slots.size(); i > 0; --i)
					{
						const auto& sl = p10Slots[i - 1];
						if (sl->seq == req.seq &&
							static_cast<uint32_t>(sl->frame.w) == req.variant.width &&
							static_cast<uint32_t>(sl->frame.h) == req.variant.height)
						{
							out.gpu.resource = &sl->frame;
							out.gpu.width = static_cast<uint32_t>(sl->frame.w);
							out.gpu.height = static_cast<uint32_t>(sl->frame.h);
							out.gpu.keepAlive = sl;
							return true;
						}
					}
					return false;
				};
				const auto reg = memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(fill));
				Assert::IsTrue(reg == VpSkeleton::SkeletonMemo::Registration::Registered, L"P11MemoRig P10 owner fill registration");
				p10Registered = true;
			}
			const int w = tex->params.w, h = tex->params.h;
			const int B = GrainSplit::Gpu::BlockFor(scale);
			const GrainSplit::Gpu::ActiveRect activeRect{ activeX0, activeY0, activeX1, activeY1 };
			const GrainSplit::Gpu::BlockGrid grid = GrainSplit::Gpu::BlockGridOf(w, h, B, activeRect);
			const int bw = grid.bw, bh = grid.bh;
			pl_fmt f4 = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsNotNull(f4, L"rgba32f available");
			auto sl = std::make_shared<P10Slot>();
			sl->seq = seq;
			struct P10SlotGuard
			{
				pl_gpu g = nullptr;
				P10Slot* slot = nullptr;
				~P10SlotGuard()
				{
					if (g && slot)
					{
						pl_tex_destroy(g, &slot->split);
						pl_tex_destroy(g, &slot->blocks);
					}
				}
			} slotGuard{ gpu, sl.get() };
			pl_tex_params sp{}; sp.w = w; sp.h = h; sp.format = f4; sp.sampleable = true; sp.storable = true;
			pl_tex_params bp{}; bp.w = bw; bp.h = bh; bp.format = f4; bp.sampleable = true; bp.storable = true;
			sl->split = pl_tex_create(gpu, &sp);
			sl->blocks = pl_tex_create(gpu, &bp);
			Assert::IsTrue(sl->split && sl->blocks, L"P10 target textures created");
			GrainSplit::Gpu::Options opt;
			opt.seq = seq;
			opt.targets.split = sl->split;
			opt.targets.blocks = sl->blocks;
			opt.activeX0 = activeX0;
			opt.activeY0 = activeY0;
			opt.activeX1 = activeX1;
			opt.activeY1 = activeY1;
			GrainSplit::Gpu::Splitter splitter;
			struct SplitterGuard
			{
				pl_gpu g = nullptr;
				GrainSplit::Gpu::Splitter& s;
				~SplitterGuard() { if (g) s.Release(g); }
			} splitterGuard{ gpu, splitter };
			Assert::IsTrue(splitter.Compute(gpu, dispatch, tex, 0, codeUnit, scale, B, GrainSplit::Params(), opt),
				L"P11MemoRig OfferP10 splitter compute");
			sl->frame = splitter.Out();
			p10Slots.push_back(std::move(sl));
			slotGuard.slot = nullptr;
		}
	};
}
