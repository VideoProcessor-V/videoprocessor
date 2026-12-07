// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CF-D red A round 2 (tests only): the SHARED grain products a debander test supplies now that VpDebander has no private split
// (cf-d-spec.md Item 1: the split needs (P10 | P10c | kBandMemo) AND P11; a plane without them is returned unchanged). The production
// owners on one SkeletonMemo with its own GPU device: P13 (SourcePlanes), optionally the P10 / P10c variant owner, optionally the GPU
// kBandMemo owner over a kP1HalfLuma view of the exact 2 x 2 box mean (the half-band input the deleted SplitLowBand made itself), and
// the P11 owner (regions/P11CropFill.h: since CF-D A it serves the full-plane SIZED key the debander asks when no lane slot answers).
// No P12 (its owner needs the lane light-level kernel, LightLevelKernelRig.h): the debander then reads no JND term, as before.
// ServeP13AndP11 / OfferPlanes are the pieces for tests that already build their own memo.
#pragma once

#include "CppUnitTest.h"
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>

#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace VpvTestSupport
{
	// The debander's pause reason (VpDebander::Module::GrainProductsMissingReason, CF-D A blue 434aad415): non-empty while the last
	// Apply returned a plane unchanged for want of the shared grain products. Resolved at compile time so the test project also
	// builds against 953515e85 (the red phase), where the module has no such state: there it reads "" (never paused), so every
	// decline check fails for the right reason (the plane was debanded privately) and every served check reads as served.
	template <class M>
	auto PauseReasonOf(const M& m, int) -> decltype(m.GrainProductsMissingReason(), std::string())
	{
		return m.GrainProductsMissingReason();
	}
	template <class M>
	std::string PauseReasonOf(const M&, long)
	{
		return std::string();
	}
	inline std::string PauseReason(const VpDebander::Module& m) { return PauseReasonOf(m, 0); }

	// P13 and the P11 owner on a test's own memo (the memo's host must be the one OfferPlanes offers on).
	inline void ServeP13AndP11(VpSkeleton::SkeletonMemo& memo)
	{
		using namespace Microsoft::VisualStudio::CppUnitTestFramework;
		using Reg = VpSkeleton::SkeletonMemo::Registration;
		Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu, Vpv::Capture::SourcePlanes::kUnit,
			Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered, L"P13 owner registered");
		Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu, Vpv::Regions::kP11CropUnit,
			Vpv::Regions::MakeP11CropOwnerFill()) == Reg::Registered, L"P11 owner registered");
	}

	// The frame's planes as P13 for `seq` on `host` (luma + optional semi-planar or second chroma plane; the frame's repr).
	inline void OfferPlanes(const void* host, uint64_t seq, const pl_frame& frame)
	{
		using namespace Microsoft::VisualStudio::CppUnitTestFramework;
		Vpv::Capture::SourcePlaneSet set;
		set.seq = seq;
		set.planes = frame.num_planes;
		for (int p = 0; p < frame.num_planes && p < 4; ++p)
		{
			set.tex[p] = frame.planes[p].texture;
			set.components[p] = frame.planes[p].components;
		}
		set.repr = frame.repr;
		set.color = frame.color;
		set.sourceBits = frame.repr.bits.color_depth > 0 ? frame.repr.bits.color_depth : 10;
		set.rgb = frame.repr.sys == PL_COLOR_SYSTEM_RGB;
		set.fullRange = frame.repr.levels == PL_COLOR_LEVELS_FULL;
		set.origin = "cf-d shared products rig";
		Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(host, set), L"P13 offer");
	}

	// A lane-layout P11 re_s1 grid for a w x h luma (B = RegionEvidence::BlockSizeFor(h)), every block the zero tensor (no contour,
	// lap_e 0: the split's base is the low band alone and the texture damp is off). The caller destroys it.
	inline pl_tex UploadZeroP11(pl_gpu gpu, int w, int h)
	{
		const int B = RegionEvidence::BlockSizeFor(h);
		const int gw = (w + B - 1) / B, gh = (h + B - 1) / B;
		const std::vector<float> zeros(static_cast<size_t>(gw) * gh * 4u, 0.0f);
		pl_tex_params p{};
		p.w = gw;
		p.h = gh;
		p.format = pl_find_named_fmt(gpu, "rgba32f");
		p.sampleable = true;
		p.initial_data = zeros.data();
		return pl_tex_create(gpu, &p);
	}

	// The DEFAULT-key P11 as the lane slot hands it (no variant axis: a crop or sized key is never answered by it), from `tensor`.
	inline void ServePlainP11(VpSkeleton::SkeletonMemo& memo, pl_tex tensor)
	{
		using namespace Microsoft::VisualStudio::CppUnitTestFramework;
		VpSkeleton::OwnerFill f;
		f.view = true;
		f.frameScoped = true;
		f.fill = [tensor](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
			out.gpu.resource = const_cast<void*>(static_cast<const void*>(tensor));
			out.gpu.view = out.gpu.resource;
			out.gpu.width = static_cast<uint32_t>(tensor->params.w);
			out.gpu.height = static_cast<uint32_t>(tensor->params.h);
			return true;
		};
		Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
			VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(f))
			== VpSkeleton::SkeletonMemo::Registration::Registered, L"plain P11 registered");
	}

	// The exact 2 x 2 box mean of r16 luma codes (10-bit codes << 6) as r16 UNORM: (sum of four) x 16 = mean x 64, no rounding.
	inline std::vector<uint16_t> ExactHalfRaw(const std::vector<int>& codes10, int w, int h)
	{
		const int hw = (w + 1) / 2, hh = (h + 1) / 2;
		std::vector<uint16_t> raw(static_cast<size_t>(hw) * hh);
		for (int y = 0; y < hh; ++y)
			for (int x = 0; x < hw; ++x)
			{
				const int x0 = (std::min)(2 * x, w - 1), x1 = (std::min)(2 * x + 1, w - 1);
				const int y0 = (std::min)(2 * y, h - 1), y1 = (std::min)(2 * y + 1, h - 1);
				const int sum = codes10[static_cast<size_t>(y0) * w + x0] + codes10[static_cast<size_t>(y0) * w + x1]
					+ codes10[static_cast<size_t>(y1) * w + x0] + codes10[static_cast<size_t>(y1) * w + x1];
				raw[static_cast<size_t>(y) * hw + x] = static_cast<uint16_t>(sum * 16);
			}
		return raw;
	}

	struct DebandSharedProducts
	{
		static constexpr unsigned kP10 = 1u, kBandMemo = 2u, kP11 = 4u;
		pl_gpu gpu = nullptr;
		int hostTag = 0;
		std::unique_ptr<Vpv::Skeleton::OwnerGpuDevice> dev;
		std::unique_ptr<VpSkeleton::SkeletonMemo> memo;
		GrainSplit::Gpu::VariantOwner p10;
		std::shared_ptr<Vpv::GrainBand::Counters> band = std::make_shared<Vpv::GrainBand::Counters>();
		std::vector<std::pair<uint64_t, pl_tex>> halves;   // owned: the kP1HalfLuma views

		// `serve`: the product groups this memo has owners for (kP11 alone = P13 + P11 only).
		DebandSharedProducts(pl_gpu g, unsigned serve, int maxW, int maxH, int maxChromaW = 0, int maxChromaH = 0) : gpu(g)
		{
			using namespace Microsoft::VisualStudio::CppUnitTestFramework;
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			dev = std::make_unique<Vpv::Skeleton::OwnerGpuDevice>(gpu);
			memo = std::make_unique<VpSkeleton::SkeletonMemo>();
			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(true);
			memo->SetGpuBudget(true, uint64_t(1) << 29);
			memo->SetGpuDevice(dev.get());
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered, L"P13 owner registered");
			if ((serve & kP11) != 0u)
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					Vpv::Regions::kP11CropUnit, Vpv::Regions::MakeP11CropOwnerFill()) == Reg::Registered, L"P11 owner registered");
			if ((serve & kP10) != 0u)
			{
				Assert::IsTrue(p10.Register(*memo, maxW, maxH) == Reg::Registered, L"P10 owner registered");
				if (maxChromaW > 0 && maxChromaH > 0)
					Assert::IsTrue(p10.RegisterChroma(*memo, maxChromaW, maxChromaH) == Reg::Registered, L"P10c owner registered");
			}
			if ((serve & kBandMemo) != 0u)
			{
				VpSkeleton::OwnerFill half;
				half.view = true;
				half.frameScoped = true;
				half.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					for (const auto& h : halves)
						if (h.first == req.seq)
						{
							out.gpu.resource = const_cast<void*>(static_cast<const void*>(h.second));
							out.gpu.view = out.gpu.resource;
							out.gpu.width = static_cast<uint32_t>(h.second->params.w);
							out.gpu.height = static_cast<uint32_t>(h.second->params.h);
							return true;
						}
					out.declineReason = "test P1: no half plane for this frame";
					return false;
				};
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma), std::move(half)) == Reg::Registered, L"P1 half registered");
				VpSkeleton::Dims d;
				d.width = static_cast<uint32_t>(maxW);
				d.height = static_cast<uint32_t>(maxH);
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Gpu, Vpv::GrainBand::kBandMemoUnit,
					Vpv::GrainBand::MakeBandMemoOwnerFill(Vpv::GrainBand::BandMemoReserveBytes(d), band)) == Reg::Registered,
					L"kBandMemo owner registered");
			}
		}
		~DebandSharedProducts()
		{
			if (memo)
				memo->ReleaseGpuSpots();
			Vpv::Capture::SourcePlanes::Forget(&hostTag);
			if (dev)
				dev->Release();
			for (auto& h : halves)
				if (gpu && h.second)
					pl_tex_destroy(gpu, &h.second);
		}
		DebandSharedProducts(const DebandSharedProducts&) = delete;
		DebandSharedProducts& operator=(const DebandSharedProducts&) = delete;

		void BeginFrame()
		{
			Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
		}

		// P13 for `seq` = the frame's planes; with `lumaCodes10` (the luma's 10-bit codes, r16 << 6) also its kP1HalfLuma view.
		void Offer(uint64_t seq, const pl_frame& frame, const std::vector<int>* lumaCodes10 = nullptr)
		{
			using namespace Microsoft::VisualStudio::CppUnitTestFramework;
			OfferPlanes(&hostTag, seq, frame);
			if (lumaCodes10 == nullptr)
				return;
			for (const auto& h : halves)
				if (h.first == seq)
					return;
			const int w = frame.planes[0].texture->params.w, h = frame.planes[0].texture->params.h;
			const std::vector<uint16_t> raw = ExactHalfRaw(*lumaCodes10, w, h);
			pl_tex_params p{};
			p.w = (w + 1) / 2;
			p.h = (h + 1) / 2;
			p.format = pl_find_named_fmt(gpu, "r16");
			p.sampleable = true;
			p.initial_data = raw.data();
			pl_tex t = pl_tex_create(gpu, &p);
			Assert::IsNotNull(t, L"half plane upload");
			halves.emplace_back(seq, t);
		}
		VpSkeleton::SkeletonMemo* Memo() { return memo.get(); }
	};
}
