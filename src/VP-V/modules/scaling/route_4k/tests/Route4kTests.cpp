// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Q2-B2 (scaling.route_4k): adversarial contract verification for Route4k.
//   - Route4kCpuTests (CPU): pipeline chain order & graduation, off / slot-off / Original byte-identical
//     zero-cost bypass, rebased_only vs always_4k routing, derived SourceGeometrySet ratios (no fixed x2),
//     no-double-upscale invariant with same-input unrouted negative control, HybridBlend single-law CPU
//     parity, and visible failure reporting (LastError / Failures / Fallback).
//   - Route4kGpuTests (GpuWarp): BTB/WTW extended-range preservation through hybrid f32 compute blend
//     with same-input [0, 1] UNORM clipping negative control, plus GPU HybridBlend law parity against
//     independent ScalerPass branches and chroma siting preservation.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <VP-V/modules/scaling/shared/ScalerPass.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Route4kTestsNs
{
	std::wstring Wide(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}

	struct GpuDevice
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_dispatch dispatch = nullptr;

		~GpuDevice()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			log = pl_log_create(PL_API_VER, &lp);
			std::string name;
			const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			d3d11 = pl_d3d11_create(log, &params);
			if (!d3d11)
				return false;
			dispatch = pl_dispatch_create(log, d3d11->gpu);
			return dispatch != nullptr;
		}
		pl_gpu Gpu() const { return d3d11 ? d3d11->gpu : nullptr; }
	};

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~TexGuard() { if (tex && gpu) pl_tex_destroy(gpu, &tex); }
		TexGuard(const TexGuard&) = delete;
		TexGuard& operator=(const TexGuard&) = delete;
	};

	struct Route4kGuard
	{
		pl_gpu gpu = nullptr;
		Route4k::Module& mod;
		Route4kGuard(pl_gpu g, Route4k::Module& m) : gpu(g), mod(m) {}
		~Route4kGuard() { mod.Release(gpu); }
		Route4kGuard(const Route4kGuard&) = delete;
		Route4kGuard& operator=(const Route4kGuard&) = delete;
	};

	struct ScalerGuard
	{
		pl_gpu gpu = nullptr;
		ScalerPass::Module& mod;
		ScalerGuard(pl_gpu g, ScalerPass::Module& m) : gpu(g), mod(m) {}
		~ScalerGuard() { mod.Release(gpu); }
		ScalerGuard(const ScalerGuard&) = delete;
		ScalerGuard& operator=(const ScalerGuard&) = delete;
	};

	bool DownloadFloatComponents(pl_gpu gpu, pl_tex tex, int expectedComponents, std::vector<float>& out)
	{
		if (!gpu || !tex || !tex->params.format)
			return false;
		const pl_fmt fmt = tex->params.format;
		if (fmt->type != PL_FMT_FLOAT || fmt->component_depth[0] != 32 || fmt->num_components != expectedComponents)
			return false;
		pl_tex_params rp{};
		rp.w = tex->params.w;
		rp.h = tex->params.h;
		rp.format = fmt;
		rp.host_readable = true;
		rp.blit_dst = true;
		TexGuard readable(gpu, pl_tex_create(gpu, &rp));
		if (!readable.tex)
			return false;
		pl_tex_blit_params bp{};
		bp.src = tex;
		bp.dst = readable.tex;
		pl_tex_blit(gpu, &bp);
		out.assign(static_cast<size_t>(rp.w) * rp.h * expectedComponents, 0.0f);
		pl_tex_transfer_params dp{};
		dp.tex = readable.tex;
		dp.ptr = out.data();
		return pl_tex_download(gpu, &dp);
	}

	bool DownloadFloats(pl_gpu gpu, pl_tex tex, std::vector<float>& out)
	{
		return DownloadFloatComponents(gpu, tex, 1, out);
	}

	TEST_CLASS(Route4kCpuTests)
	{
	public:
		TEST_METHOD(ChainOrderAndGraduation)
		{
			const PipelineSlots::Info& route = PipelineSlots::Get(PipelineSlots::Id::ScalingRoute4k);
			const PipelineSlots::Info& rebase = PipelineSlots::Get(PipelineSlots::Id::ScalingRebase);
			const PipelineSlots::Info& restore = PipelineSlots::Get(PipelineSlots::Id::RepairTextureRestore);
			const PipelineSlots::Info& refine = PipelineSlots::Get(PipelineSlots::Id::ScalingRefine);
			const PipelineSlots::Info& output = PipelineSlots::Get(PipelineSlots::Id::ScalingOutput);

			Assert::AreEqual(std::string("scaling.route_4k"), std::string(route.name));
			Assert::IsTrue(route.status == PipelineSlots::Status::Built, L"scaling.route_4k must be graduated to Built");
			Assert::AreEqual(100, route.order, L"scaling.route_4k designed order must be 100");
			Assert::IsTrue(route.origin == PipelineSlots::Origin::Vp, L"scaling.route_4k must be Origin::Vp");
			Assert::IsTrue(route.hook == PipelineSlots::HookPoint::Prepass, L"scaling.route_4k runs at Prepass");
			Assert::IsTrue(route.order > rebase.order && rebase.order == 60,
				L"scaling.route_4k must run strictly after scaling.rebase (60)");
			Assert::IsTrue(route.order > restore.order && restore.order == 90,
				L"scaling.route_4k must run strictly after repair.texture_restore (90)");
			Assert::IsTrue(route.order < refine.order && refine.order == 110,
				L"scaling.route_4k must run strictly before scaling.refine (110)");
			Assert::IsTrue(route.order < output.order && output.order == 160,
				L"scaling.route_4k must run strictly before scaling.output (160)");
			Assert::IsTrue(EntranceSegment::StageFor(PipelineSlots::Id::ScalingRoute4k) == EntranceSegment::Stage::Route4k);
			Assert::IsTrue(EntranceSegment::Wired(EntranceSegment::Stage::Route4k),
				L"S3-B2: graduated Status::Built scaling.route_4k slot must be wired in EntranceSegment (not a no-op Placeholder)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OffSlotOffOriginalByteIdenticalAndZeroGpuCost)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OffSlotOffOriginalByteIdenticalAndZeroGpuCost)
		{
			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Off;
			const Route4k::PlanResult offPlan = Route4k::Plan(1920, 1080, 3840, 2160, 3840, 2160, true, true, false, cfg);
			Assert::IsFalse(offPlan.shouldRun, L"Mode::Off must not run");

			cfg.mode = Route4k::Mode::Always4k;
			const Route4k::PlanResult slotOffPlan = Route4k::Plan(1920, 1080, 3840, 2160, 3840, 2160, true, false, false, cfg);
			Assert::IsFalse(slotOffPlan.shouldRun, L"!slotRuns must not run");

			const Route4k::PlanResult origPlan = Route4k::Plan(1920, 1080, 3840, 2160, 3840, 2160, true, true, true, cfg);
			Assert::IsFalse(origPlan.shouldRun, L"originalPathway == true must not run");

			// Byte-identical pass-through with zero GPU work (nullptr gpu & dispatch succeed without failure).
			static int dummyY = 0;
			static int dummyUV = 0;
			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = reinterpret_cast<pl_tex>(&dummyY);
			src.planes[0].shift_x = 0.0f;
			src.planes[0].shift_y = 0.0f;
			src.planes[1].texture = reinterpret_cast<pl_tex>(&dummyUV);
			src.planes[1].shift_x = -0.5f;
			src.planes[1].shift_y = 0.25f;
			src.crop = { 12.0f, 8.0f, 1908.0f, 1072.0f };

			Route4k::Module mod;
			for (const Route4k::PlanResult* p : { &offPlan, &slotOffPlan, &origPlan })
			{
				pl_frame out{};
				Assert::IsTrue(mod.Apply(nullptr, nullptr, src, *p, cfg, out),
					L"bypass Apply with !plan.shouldRun must succeed with null GPU/dispatch");
				Assert::AreEqual(src.num_planes, out.num_planes);
				Assert::IsTrue(out.planes[0].texture == src.planes[0].texture, L"plane 0 pointer unchanged");
				Assert::IsTrue(out.planes[1].texture == src.planes[1].texture, L"plane 1 pointer unchanged");
				Assert::AreEqual(src.planes[1].shift_x, out.planes[1].shift_x);
				Assert::AreEqual(src.planes[1].shift_y, out.planes[1].shift_y);
				Assert::AreEqual(src.crop.x0, out.crop.x0);
				Assert::AreEqual(src.crop.y0, out.crop.y0);
				Assert::AreEqual(src.crop.x1, out.crop.x1);
				Assert::AreEqual(src.crop.y1, out.crop.y1);
				Assert::AreEqual(0ull, mod.Failures(), L"bypass must incur zero failures");
				Assert::IsTrue(mod.LastError().empty(), L"bypass must leave LastError empty");
				Assert::IsFalse(mod.Fallback().engaged, L"bypass must not engage Fallback()");
			}
		}

		TEST_METHOD(RebasedOnlyVsAlways4kAndDerivedGeometryRatios)
		{
			// Mode & kernel token parsers + negative controls on invalid tokens.
			bool ok = false;
			Assert::IsTrue(Route4k::ParseMode("off", &ok) == Route4k::Mode::Off && ok);
			Assert::IsTrue(Route4k::ParseMode("rebased_only", &ok) == Route4k::Mode::RebasedOnly && ok);
			Assert::IsTrue(Route4k::ParseMode("always_4k", &ok) == Route4k::Mode::Always4k && ok);
			Assert::IsTrue(Route4k::ParseMode("2x", &ok) == Route4k::Mode::Off && !ok,
				L"negative control: unknown mode token must set ok=false");
			ScalerKernels::Spec parsed;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", parsed) && parsed.kind == ScalerKernels::Kind::Lanczos && parsed.radius == 3);
			Assert::IsTrue(Route4k::ParseKernel("hermite", parsed) && parsed.kind == ScalerKernels::Kind::Hermite);
			Assert::IsFalse(Route4k::ParseKernel("bogus_kernel", parsed),
				L"negative control: unknown kernel token must return false");

			Route4k::Config rebasedCfg;
			rebasedCfg.mode = Route4k::Mode::RebasedOnly;
			Route4k::Config alwaysCfg;
			alwaysCfg.mode = Route4k::Mode::Always4k;

			// 1. Re-based 1080p on 4K delivered/output: runs in BOTH modes.
			const Route4k::PlanResult rBoth = Route4k::Plan(1920, 1080, 3840, 2160, 3840, 2160, true, true, false, rebasedCfg);
			const Route4k::PlanResult aBoth = Route4k::Plan(1920, 1080, 3840, 2160, 3840, 2160, true, true, false, alwaysCfg);
			Assert::IsTrue(rBoth.shouldRun && !rBoth.oneAxis && rBoth.geometry.dstW == 3840 && rBoth.geometry.dstH == 2160);
			Assert::IsTrue(aBoth.shouldRun && !aBoth.oneAxis && aBoth.geometry.dstW == 3840 && aBoth.geometry.dstH == 2160);

			// 2. Native (non-rebased) 1080p on 4K output: RebasedOnly abstains, Always4k runs.
			const Route4k::PlanResult rNative = Route4k::Plan(1920, 1080, 1920, 1080, 3840, 2160, false, true, false, rebasedCfg);
			const Route4k::PlanResult aNative = Route4k::Plan(1920, 1080, 1920, 1080, 3840, 2160, false, true, false, alwaysCfg);
			Assert::IsFalse(rNative.shouldRun, L"native 1080p must abstain in RebasedOnly");
			Assert::IsTrue(aNative.shouldRun && aNative.geometry.dstW == 3840 && aNative.geometry.dstH == 2160,
				L"native 1080p must run in Always4k");

			// 3. Native 4K (already at/above target): BOTH abstain, never downscales!
			Assert::IsFalse(Route4k::Plan(3840, 2160, 3840, 2160, 3840, 2160, true, true, false, rebasedCfg).shouldRun);
			Assert::IsFalse(Route4k::Plan(3840, 2160, 3840, 2160, 3840, 2160, false, true, false, alwaysCfg).shouldRun);
			Assert::IsFalse(Route4k::Plan(4096, 2160, 3840, 2160, 3840, 2160, false, true, false, alwaysCfg).shouldRun,
				L"4096x2160 on 3840x2160 target must abstain (never downscales)");

			// 4. Non-2x geometries: exact per-axis derived ratios (no fixed-x2 assumption).
			// 720p -> 4K (3x)
			const Route4k::DerivedGeometry d720 = Route4k::DerivedGeometryRatios(1280, 720, 3840, 2160);
			const Route4k::PlanResult p720 = Route4k::Plan(1280, 720, 3840, 2160, 3840, 2160, true, true, false, rebasedCfg);
			Assert::IsTrue(p720.shouldRun && p720.geometry.dstW == 3840 && p720.geometry.dstH == 2160);
			Assert::AreEqual(3.0, d720.ratioX, 1e-9);
			Assert::AreEqual(3.0, d720.ratioY, 1e-9);
			Assert::AreEqual(3.0, p720.geometry.factorX, 1e-9);
			Assert::AreEqual(3.0, p720.geometry.factorY, 1e-9);
			Assert::IsTrue(std::fabs(d720.ratioX - 2.0) > 0.5, L"negative control: 720p->4K is 3x, not fixed 2x");

			// Non-square SD 720x576 -> 3840x2160 (unequal per-axis ratios: 5.333... x 3.75)
			const Route4k::DerivedGeometry dPal = Route4k::DerivedGeometryRatios(720, 576, 3840, 2160);
			const Route4k::PlanResult pPal = Route4k::Plan(720, 576, 3840, 2160, 3840, 2160, true, true, false, rebasedCfg);
			Assert::IsTrue(pPal.shouldRun && pPal.geometry.dstW == 3840 && pPal.geometry.dstH == 2160);
			Assert::AreEqual(3840.0 / 720.0, dPal.ratioX, 1e-9);
			Assert::AreEqual(2160.0 / 576.0, dPal.ratioY, 1e-9);
			Assert::AreEqual(3840.0 / 720.0, pPal.geometry.factorX, 1e-9);
			Assert::AreEqual(2160.0 / 576.0, pPal.geometry.factorY, 1e-9);
			Assert::IsTrue(std::fabs(dPal.ratioX - dPal.ratioY) > 1.0,
				L"non-square SD must keep distinct per-axis ratios (no isotropic/fixed-2x assumption)");

			// 1440p -> 4K (1.5x)
			const Route4k::DerivedGeometry d1440 = Route4k::DerivedGeometryRatios(2560, 1440, 3840, 2160);
			const Route4k::PlanResult p1440 = Route4k::Plan(2560, 1440, 3840, 2160, 3840, 2160, true, true, false, rebasedCfg);
			Assert::IsTrue(p1440.shouldRun && p1440.geometry.dstW == 3840 && p1440.geometry.dstH == 2160);
			Assert::AreEqual(1.5, d1440.ratioX, 1e-9);
			Assert::AreEqual(1.5, d1440.ratioY, 1e-9);
			Assert::AreEqual(1.5, p1440.geometry.factorX, 1e-9);
			Assert::AreEqual(1.5, p1440.geometry.factorY, 1e-9);
			Assert::IsTrue(std::fabs(d1440.ratioX - 2.0) > 0.4, L"negative control: 1440p->4K is 1.5x, not fixed 2x");

			// 5. One-axis and mixed-axis no-downscale cases:
			// H-only: 1920x2160 -> 3840x2160
			const Route4k::PlanResult pHOnly = Route4k::Plan(1920, 2160, 3840, 2160, 3840, 2160, true, true, false, rebasedCfg);
			Assert::IsTrue(pHOnly.shouldRun && pHOnly.oneAxis, L"1920x2160 -> 3840x2160 must run as one-axis");
			Assert::AreEqual(3840, pHOnly.geometry.dstW);
			Assert::AreEqual(2160, pHOnly.geometry.dstH);
			Assert::AreEqual(2.0, pHOnly.geometry.factorX, 1e-9);
			Assert::AreEqual(1.0, pHOnly.geometry.factorY, 1e-9);

			// V-only: 3840x1080 -> 3840x2160
			const Route4k::PlanResult pVOnly = Route4k::Plan(3840, 1080, 3840, 2160, 3840, 2160, true, true, false, rebasedCfg);
			Assert::IsTrue(pVOnly.shouldRun && pVOnly.oneAxis, L"3840x1080 -> 3840x2160 must run as one-axis");
			Assert::AreEqual(3840, pVOnly.geometry.dstW);
			Assert::AreEqual(2160, pVOnly.geometry.dstH);
			Assert::AreEqual(1.0, pVOnly.geometry.factorX, 1e-9);
			Assert::AreEqual(2.0, pVOnly.geometry.factorY, 1e-9);

			// Mixed-axis no-downscale: 4096x1080 on 3840x2160 target keeps 4096 width (never downscales X) and upscales Y 2x!
			const Route4k::PlanResult pMixed = Route4k::Plan(4096, 1080, 3840, 2160, 3840, 2160, true, true, false, alwaysCfg);
			Assert::IsTrue(pMixed.shouldRun && pMixed.oneAxis, L"4096x1080 on 3840x2160 must run as one-axis (Y only)");
			Assert::AreEqual(4096, pMixed.geometry.dstW, L"mixed-axis must never downscale wider X axis");
			Assert::AreEqual(2160, pMixed.geometry.dstH);
			Assert::AreEqual(1.0, pMixed.geometry.factorX, 1e-9);
			Assert::AreEqual(2.0, pMixed.geometry.factorY, 1e-9);
		}

		TEST_METHOD(NoDoubleUpscaleInvariantAndUnroutedNegativeControl)
		{
			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::RebasedOnly;
			const Route4k::PlanResult plan = Route4k::Plan(1920, 1080, 3840, 2160, 3840, 2160, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun && plan.geometry.dstW == 3840 && plan.geometry.dstH == 2160);

			// Routed path: zero downstream upscale (single upscale only).
			Assert::IsFalse(Route4k::WillDownstreamUpscale(plan, 1920, 1080, 3840, 2160),
				L"after Route4k 1080p->4K, WillDownstreamUpscale must be false");
			Assert::IsFalse(AdaptiveDownscale::UpscaleAxesOf(
				static_cast<float>(plan.geometry.dstW), static_cast<float>(plan.geometry.dstH),
				3840.0f, 2160.0f).any,
				L"AdaptiveDownscale::UpscaleAxesOf must see zero upscale after Route4k");

			// Mandatory same-input negative control: naive unrouted 1920x1080 passed downstream to 3840x2160
			// DOES trigger downstream upscale!
			Route4k::Config offCfg;
			offCfg.mode = Route4k::Mode::Off;
			const Route4k::PlanResult offPlan = Route4k::Plan(1920, 1080, 3840, 2160, 3840, 2160, true, true, false, offCfg);
			Assert::IsTrue(Route4k::WillDownstreamUpscale(offPlan, 1920, 1080, 3840, 2160),
				L"negative control: without Route4k, downstream WillDownstreamUpscale triggers");
			Assert::IsTrue(AdaptiveDownscale::UpscaleAxesOf(1920.0f, 1080.0f, 3840.0f, 2160.0f).any,
				L"negative control: unrouted 1920x1080 triggers AdaptiveDownscale::UpscaleAxesOf");
		}

		TEST_METHOD(HybridBlendSingleLawParityAndFailureVisibility)
		{
			const float probes[] = { -0.0625f, 0.0f, 0.5f, 1.0f, 1.09375f };
			const float weights[] = { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };
			for (float s : probes)
				for (float f : probes)
					for (float wb : weights)
						for (float e : { 0.0f, 0.4f, 1.0f })
							for (float g : { 0.4f, 1.0f })
								for (float m : { 0.25f, 1.0f })
								{
									HybridBlend::Terms t;
									t.wBase = wb;
									t.edge = e;
									t.grain = g;
									t.motion = m;
									const float direct = HybridBlend::BlendLuma(s, f, HybridBlend::Weight(t));
									const float viaRoute = Route4k::HybridBlendLumaReference(s, f, wb, e, g, m);
									Assert::IsTrue(viaRoute == direct,
										L"Route4k::HybridBlendLumaReference must equal HybridBlend bit-for-bit");
								}

			// Visible failure reporting when plan.shouldRun == true and gpu == nullptr.
			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			const Route4k::PlanResult activePlan = Route4k::Plan(1920, 1080, 3840, 2160, 3840, 2160, true, true, false, cfg);
			Assert::IsTrue(activePlan.shouldRun);

			pl_frame src{};
			pl_frame out{};
			out.crop = { 7.0f, 11.0f, 13.0f, 17.0f };
			Route4k::Module mod;
			Assert::IsFalse(mod.Apply(nullptr, nullptr, src, activePlan, cfg, out),
				L"Apply with null GPU on active plan must fail");
			Assert::AreEqual(7.0f, out.crop.x0, L"failed Apply must leave out untouched");
			Assert::AreEqual(17.0f, out.crop.y1, L"failed Apply must leave out untouched");
			Assert::AreEqual(1ull, mod.Failures(), L"failed Apply must increment Failures()");
			Assert::IsFalse(mod.LastError().empty(), L"failed Apply must populate LastError()");
			const FallbackCatalog::Decision fb = mod.Fallback();
			Assert::IsTrue(fb.engaged, L"failed Apply must engage Fallback()");
			Assert::AreEqual(std::string("4K route"), fb.id, L"Fallback id must be '4K route'");
			Assert::IsTrue(fb.reason.rfind("4K route: off (", 0) == 0,
				(L"Fallback reason must start with '4K route: off (', got: " + Wide(fb.reason)).c_str());
		}
	};

	TEST_CLASS(Route4kGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(BtbWtwExtendedRangePreservedOnGpuWithUnormNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BtbWtwExtendedRangePreservedOnGpuWithUnormNegativeControl)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 48;
			const int dw = 128, dh = 96;
			const float kBtb = -0.0625f;
			const float kMid = 0.50f;
			const float kWtw = 1.09375f;

			std::vector<float> srcPixels(static_cast<size_t>(sw) * sh, kMid);
			for (int y = 0; y < sh; ++y)
			{
				const float val = (y < 16) ? kBtb : (y < 32 ? kMid : kWtw);
				for (int x = 0; x < sw; ++x)
					srcPixels[static_cast<size_t>(y) * sw + x] = val;
			}

			// Mandatory in-test negative control on the exact same input: [0, 1] UNORM clamp clips BTB & WTW!
			const float clampedBtb = (std::min)(1.0f, (std::max)(0.0f, srcPixels[static_cast<size_t>(8) * sw + 32]));
			const float clampedWtw = (std::min)(1.0f, (std::max)(0.0f, srcPixels[static_cast<size_t>(40) * sw + 32]));
			Assert::IsTrue(std::fabs(clampedBtb - kBtb) >= 0.06f,
				L"negative control: [0,1] UNORM clamp clips BTB -0.0625 to 0.0 (error >= 0.06)");
			Assert::IsTrue(std::fabs(clampedWtw - kWtw) >= 0.09f,
				L"negative control: [0,1] UNORM clamp clips WTW +1.09375 to 1.0 (error >= 0.09)");

			pl_fmt r32f = pl_find_named_fmt(gpu, "r32f");
			Assert::IsNotNull(r32f, L"r32f format required");
			pl_tex_params sp{};
			sp.w = sw;
			sp.h = sh;
			sp.format = r32f;
			sp.sampleable = true;
			sp.initial_data = srcPixels.data();
			TexGuard srcTex(gpu, pl_tex_create(gpu, &sp));
			Assert::IsNotNull(srcTex.tex, L"source r32f upload failed");

			pl_frame srcFrame{};
			srcFrame.num_planes = 1;
			srcFrame.planes[0].texture = srcTex.tex;
			srcFrame.planes[0].components = 1;
			srcFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			srcFrame.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.5f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.5f;
			cfg.safeAntiring = 0.5f;
			cfg.preferFloat32 = true;

			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun && plan.geometry.dstW == dw && plan.geometry.dstH == dh);

			Route4k::Module mod;
			Route4kGuard modGuard(gpu, mod);
			pl_frame outFrame{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, srcFrame, plan, cfg, outFrame, 0),
				Wide("Route4k::Apply failed: " + mod.LastError()).c_str());
			Assert::AreEqual(0ull, mod.Failures());
			// POD2-H3 (432818710): static hybrid weights (wBase > 0 without live e/g/m maps) visibly surface Fallback().
			Assert::IsTrue(mod.Fallback().engaged && mod.Fallback().reason.find("static hybrid weights") != std::string::npos,
				L"POD2-H3: static wBase=0.5 visibly engages static hybrid weights fallback");
			Assert::IsNotNull(outFrame.planes[0].texture);
			Assert::AreEqual(dw, outFrame.planes[0].texture->params.w);
			Assert::AreEqual(dh, outFrame.planes[0].texture->params.h);

			std::vector<float> got;
			Assert::IsTrue(DownloadFloats(gpu, outFrame.planes[0].texture, got), L"r32f download failed");

			// Interior of each band (margin >= 8 dest rows = 4 source rows > Lanczos3 radius 3).
			const float kTol = 1e-4f;
			for (int y = 8; y < 24; ++y)
				for (int x = 8; x < dw - 8; ++x)
				{
					const float v = got[static_cast<size_t>(y) * dw + x];
					Assert::IsTrue(v < -0.05f && std::fabs(v - kBtb) <= kTol,
						(L"BTB clipped or distorted at (" + std::to_wstring(x) + L"," + std::to_wstring(y) + L"): " + std::to_wstring(v)).c_str());
				}
			for (int y = 40; y < 56; ++y)
				for (int x = 8; x < dw - 8; ++x)
				{
					const float v = got[static_cast<size_t>(y) * dw + x];
					Assert::IsTrue(std::fabs(v - kMid) <= kTol,
						(L"mid-range distorted at (" + std::to_wstring(x) + L"," + std::to_wstring(y) + L"): " + std::to_wstring(v)).c_str());
				}
			for (int y = 72; y < 88; ++y)
				for (int x = 8; x < dw - 8; ++x)
				{
					const float v = got[static_cast<size_t>(y) * dw + x];
					Assert::IsTrue(v > 1.08f && std::fabs(v - kWtw) <= kTol,
						(L"WTW clipped or distorted at (" + std::to_wstring(x) + L"," + std::to_wstring(y) + L"): " + std::to_wstring(v)).c_str());
				}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(HybridBlendGpuMatchesIndependentScalerPassBranchesAndSiting)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HybridBlendGpuMatchesIndependentScalerPassBranchesAndSiting)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 48;
			const int dw = 128, dh = 96;
			const int cw = sw / 2, ch = sh / 2;
			const int dcw = dw / 2, dch = dh / 2;
			std::vector<uint16_t> lumaRaw(static_cast<size_t>(sw) * sh);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					const bool hi = ((x / 5 + y / 4) & 1) != 0;
					const double v = hi ? 0.85 : 0.15;
					lumaRaw[static_cast<size_t>(y) * sw + x] = static_cast<uint16_t>(std::lround(v * 65535.0));
				}

			// Non-uniform 2D pattern on BOTH Cb and Cr (distinct per-channel spatial gradients + edges).
			std::vector<uint16_t> chromaRaw(static_cast<size_t>(cw) * ch * 2);
			for (int y = 0; y < ch; ++y)
				for (int x = 0; x < cw; ++x)
				{
					const double cbBase = (((x * 2 + y) / 4) & 1) ? 0.82 : 0.18;
					const double cbGrad = 0.08 * (static_cast<double>(x) / (std::max)(1, cw - 1) - 0.5);
					const double crBase = (((x + y * 3) / 5) & 1) ? 0.78 : 0.22;
					const double crGrad = 0.08 * (static_cast<double>(y) / (std::max)(1, ch - 1) - 0.5);
					const size_t idx = (static_cast<size_t>(y) * cw + x) * 2;
					chromaRaw[idx + 0] = static_cast<uint16_t>(std::lround((std::min)(1.0, (std::max)(0.0, cbBase + cbGrad)) * 65535.0));
					chromaRaw[idx + 1] = static_cast<uint16_t>(std::lround((std::min)(1.0, (std::max)(0.0, crBase + crGrad)) * 65535.0));
				}

			pl_tex_params lp{};
			lp.w = sw; lp.h = sh; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaRaw.data();
			TexGuard lumaTex(gpu, pl_tex_create(gpu, &lp));
			Assert::IsNotNull(lumaTex.tex, L"luma r16 upload failed");

			pl_tex_params cp{};
			cp.w = cw; cp.h = ch; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.sampleable = true; cp.initial_data = chromaRaw.data();
			TexGuard chromaTex(gpu, pl_tex_create(gpu, &cp));
			Assert::IsNotNull(chromaTex.tex, L"chroma rg16 upload failed");

			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = lumaTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[0].shift_x = 0.0f;
			src.planes[0].shift_y = 0.0f;
			src.planes[1].texture = chromaTex.tex;
			src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.planes[1].shift_x = -0.5f;
			src.planes[1].shift_y = 0.25f;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			// Asymmetric weight (0.75f) detects swapped sharp/safe operands!
			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::RebasedOnly;
			cfg.wBase = 0.75f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.5f;
			cfg.safeAntiring = 0.5f;
			cfg.preferFloat32 = true;

			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			Route4k::Module mod;
			Route4kGuard modGuard(gpu, mod);
			pl_frame out{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0),
				Wide("Route4k::Apply failed: " + mod.LastError()).c_str());

			// Independent ground truth for plane 0: run ScalerPass sharp (lanczos3) and safe (hermite) separately
			// and blend via CPU HybridBlend::BlendLuma(s, f, 0.75f).
			ScalerPass::Module sharpRef, safeRef;
			ScalerGuard sharpGuard(gpu, sharpRef), safeGuard(gpu, safeRef);
			const ScalerPass::Source spSrc = { lumaTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			ScalerPass::Settings sharpSt;
			sharpSt.filter = cfg.sharpFilter;
			sharpSt.axis = ScalerPass::Axis::Both;
			sharpSt.plane = ScalerPass::Plane::Luma;
			sharpSt.precision = ScalerPass::Precision::F32;
			sharpSt.order = ScalerPass::Order::AcrossFirst;
			sharpSt.antiring = cfg.sharpAntiring;
			pl_tex sharpOut = nullptr;
			Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, sharpSt, sharpOut, 0));

			ScalerPass::Settings safeSt = sharpSt;
			safeSt.filter = cfg.safeFilter;
			safeSt.antiring = cfg.safeAntiring;
			pl_tex safeOut = nullptr;
			Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, safeSt, safeOut, 0));

			std::vector<float> gotBlend, refSharp, refSafe;
			Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, gotBlend));
			Assert::IsTrue(DownloadFloats(gpu, sharpOut, refSharp));
			Assert::IsTrue(DownloadFloats(gpu, safeOut, refSafe));
			Assert::AreEqual(refSharp.size(), gotBlend.size());

			float maxBranchDiff = 0.0f;
			float maxBlendErr = 0.0f;
			float maxSwappedDiff = 0.0f;
			for (size_t i = 0; i < gotBlend.size(); ++i)
			{
				maxBranchDiff = (std::max)(maxBranchDiff, std::fabs(refSharp[i] - refSafe[i]));
				const float expected = HybridBlend::BlendLuma(refSharp[i], refSafe[i], cfg.wBase);
				const float swapped = HybridBlend::BlendLuma(refSafe[i], refSharp[i], cfg.wBase);
				maxBlendErr = (std::max)(maxBlendErr, std::fabs(gotBlend[i] - expected));
				maxSwappedDiff = (std::max)(maxSwappedDiff, std::fabs(gotBlend[i] - swapped));
			}
			// Negative control 1: sharp (lanczos3) and safe (hermite) branches must genuinely differ on edges!
			Assert::IsTrue(maxBranchDiff > 0.01f,
				(L"negative control: sharp vs safe branches must differ on sharp edges, maxBranchDiff=" + std::to_wstring(maxBranchDiff)).c_str());
			// Negative control 2: swapped asymmetric blend (0.75*safe + 0.25*sharp) MUST diverge from gotBlend!
			Assert::IsTrue(maxSwappedDiff > 0.005f,
				(L"negative control: swapped BlendLuma(safe, sharp, 0.75) must diverge from gotBlend, maxSwappedDiff=" + std::to_wstring(maxSwappedDiff)).c_str());
			// GPU compute blend must match CPU HybridBlend law within float32 rounding (1e-5).
			Assert::IsTrue(maxBlendErr <= 1e-5f,
				(L"Route4k GPU blend diverged from HybridBlend CPU law: maxErr=" + std::to_wstring(maxBlendErr)).c_str());

			// Plane 1 (chroma): texture replaced, resized to dw/2 x dh/2, matches independent ScalerPass chroma reference!
			Assert::IsTrue(out.planes[1].texture != nullptr && out.planes[1].texture != src.planes[1].texture,
				L"Route4k must replace plane 1 texture with resampled chroma");
			Assert::AreEqual(dcw, out.planes[1].texture->params.w, L"resampled chroma width must equal dw / 2");
			Assert::AreEqual(dch, out.planes[1].texture->params.h, L"resampled chroma height must equal dh / 2");

			ScalerPass::Module chromaRef, chromaWrongRef;
			ScalerGuard chromaRefGuard(gpu, chromaRef), chromaWrongGuard(gpu, chromaWrongRef);
			const ScalerPass::Source cSrc = { chromaTex.tex, 0.0f, 0.0f, static_cast<float>(cw), static_cast<float>(ch) };
			ScalerPass::Settings cSt;
			cSt.filter = cfg.sharpFilter;
			cSt.axis = ScalerPass::Axis::Both;
			cSt.plane = ScalerPass::Plane::Chroma;
			cSt.precision = ScalerPass::Precision::F32;
			cSt.order = ScalerPass::Order::AcrossFirst;
			cSt.antiring = cfg.sharpAntiring;
			pl_tex chromaRefOut = nullptr;
			Assert::IsTrue(chromaRef.Apply(gpu, dev.dispatch, cSrc, dcw, dch, cSt, chromaRefOut, 0));

			ScalerPass::Settings cWrongSt = cSt;
			cWrongSt.filter = cfg.safeFilter;
			cWrongSt.antiring = cfg.safeAntiring;
			pl_tex chromaWrongOut = nullptr;
			Assert::IsTrue(chromaWrongRef.Apply(gpu, dev.dispatch, cSrc, dcw, dch, cWrongSt, chromaWrongOut, 0));

			std::vector<float> gotChroma, refChroma, wrongChroma;
			Assert::IsTrue(DownloadFloatComponents(gpu, out.planes[1].texture, 2, gotChroma), L"plane 1 rg32f download failed");
			Assert::IsTrue(DownloadFloatComponents(gpu, chromaRefOut, 2, refChroma));
			Assert::IsTrue(DownloadFloatComponents(gpu, chromaWrongOut, 2, wrongChroma));
			Assert::AreEqual(refChroma.size(), gotChroma.size());

			float maxChromaErr = 0.0f;
			float maxChromaNegDiff = 0.0f;
			for (size_t i = 0; i < gotChroma.size(); ++i)
			{
				maxChromaErr = (std::max)(maxChromaErr, std::fabs(gotChroma[i] - refChroma[i]));
				maxChromaNegDiff = (std::max)(maxChromaNegDiff, std::fabs(gotChroma[i] - wrongChroma[i]));
			}
			Assert::IsTrue(maxChromaNegDiff > 0.005f,
				(L"negative control: hermite chroma reference must differ from lanczos3 plane 1 output, maxDiff=" + std::to_wstring(maxChromaNegDiff)).c_str());
			Assert::IsTrue(maxChromaErr <= 1e-5f,
				(L"Route4k plane 1 chroma diverged from ScalerPass reference: maxErr=" + std::to_wstring(maxChromaErr)).c_str());

			// Chroma siting shifts (both X and non-zero Y) and crop updated via ChromaSiting::ShiftAfterResample.
			const float expectedShiftX = ChromaSiting::ShiftAfterResample(src.planes[1].shift_x, 2.0);
			const float expectedShiftY = ChromaSiting::ShiftAfterResample(src.planes[1].shift_y, 2.0);
			Assert::IsTrue(std::fabs(expectedShiftY - src.planes[1].shift_y) > 0.1f,
				L"premise: non-zero shift_y 0.25 must change under 2x resample (0.5 != 0.25)");
			Assert::AreEqual(expectedShiftX, out.planes[1].shift_x, 1e-6f);
			Assert::AreEqual(expectedShiftY, out.planes[1].shift_y, 1e-6f);
			Assert::AreEqual(static_cast<float>(dw), out.crop.x1, 1e-5f);
			Assert::AreEqual(static_cast<float>(dh), out.crop.y1, 1e-5f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SinglePlaneRgbHybridBlendIsLumaOnlyAndPreservesChroma)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SinglePlaneRgbHybridBlendIsLumaOnlyAndPreservesChroma)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 48;
			const int dw = 128, dh = 96;
			// Saturated RGB edges with distinct per-channel spatial transitions so lanczos3 vs hermite
			// have non-equal per-channel deltas (R-G and B-G differ between sharp and safe branches).
			std::vector<float> srcRgba(static_cast<size_t>(sw) * sh * 4);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					const bool hiRG = ((x / 5 + y / 4) & 1) != 0;
					const bool hiB = (((x + y) / 4) & 1) != 0;
					const size_t idx = (static_cast<size_t>(y) * sw + x) * 4;
					srcRgba[idx + 0] = hiRG ? 0.90f : 0.12f;
					srcRgba[idx + 1] = hiRG ? 0.16f : 0.78f;
					srcRgba[idx + 2] = hiB ? 0.92f : 0.10f;
					srcRgba[idx + 3] = 0.75f;
				}

			pl_fmt rgba32f = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsNotNull(rgba32f, L"rgba32f format required");
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = rgba32f; tp.sampleable = true; tp.initial_data = srcRgba.data();
			TexGuard srcTex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(srcTex.tex, L"source rgba32f upload failed");

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = srcTex.tex;
			src.planes[0].components = 4;
			src.planes[0].component_mapping[0] = 0;
			src.planes[0].component_mapping[1] = 1;
			src.planes[0].component_mapping[2] = 2;
			src.planes[0].component_mapping[3] = 3;
			src.repr.sys = PL_COLOR_SYSTEM_RGB;
			src.color.primaries = PL_COLOR_PRIM_BT_709;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.75f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.5f;
			cfg.safeAntiring = 0.5f;
			cfg.preferFloat32 = true;

			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			Route4k::Module mod;
			Route4kGuard modGuard(gpu, mod);
			pl_frame out{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0),
				Wide("Route4k RGB Apply failed: " + mod.LastError()).c_str());

			// Independent ScalerPass sharp & safe branches.
			ScalerPass::Module sharpRef, safeRef;
			ScalerGuard sharpGuard(gpu, sharpRef), safeGuard(gpu, safeRef);
			const ScalerPass::Source spSrc = { srcTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			ScalerPass::Settings sharpSt;
			sharpSt.filter = cfg.sharpFilter;
			sharpSt.axis = ScalerPass::Axis::Both;
			sharpSt.plane = ScalerPass::Plane::Luma;
			sharpSt.precision = ScalerPass::Precision::F32;
			sharpSt.order = ScalerPass::Order::AcrossFirst;
			sharpSt.antiring = cfg.sharpAntiring;
			pl_tex sharpOut = nullptr;
			Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, sharpSt, sharpOut, 0));

			ScalerPass::Settings safeSt = sharpSt;
			safeSt.filter = cfg.safeFilter;
			safeSt.antiring = cfg.safeAntiring;
			pl_tex safeOut = nullptr;
			Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, safeSt, safeOut, 0));

			std::vector<float> gotRgba, refSharp, refSafe;
			Assert::IsTrue(DownloadFloatComponents(gpu, out.planes[0].texture, 4, gotRgba), L"rgba32f download failed");
			Assert::IsTrue(DownloadFloatComponents(gpu, sharpOut, 4, refSharp));
			Assert::IsTrue(DownloadFloatComponents(gpu, safeOut, 4, refSafe));
			Assert::AreEqual(refSharp.size(), gotRgba.size());

			double kwD[3] = {};
			LumaCoeff::ForSystem(src.repr.sys, src.color.primaries, kwD);
			const float kw[3] = { static_cast<float>(kwD[0]), static_cast<float>(kwD[1]), static_cast<float>(kwD[2]) };

			float maxBlendRgbErr = 0.0f;
			float maxAlphaErr = 0.0f;
			float maxRouteChromaShift = 0.0f;
			float maxNaiveChromaShift = 0.0f;
			float maxNaiveVsRouteDiff = 0.0f;
			const size_t nPx = static_cast<size_t>(dw) * dh;
			for (size_t i = 0; i < nPx; ++i)
			{
				const float* s = &refSharp[i * 4];
				const float* f = &refSafe[i * 4];
				const float* g = &gotRgba[i * 4];
				float expected[3] = {};
				HybridBlend::BlendRgb(s, f, kw, cfg.wBase, expected);
				for (int c = 0; c < 3; ++c)
					maxBlendRgbErr = (std::max)(maxBlendRgbErr, std::fabs(g[c] - expected[c]));
				maxAlphaErr = (std::max)(maxAlphaErr, std::fabs(g[3] - s[3]));

				// Luma-only blend adds identical scalar delta to R, G, B -> preserves sharp R-G and B-G exactly!
				const float sharpRG = s[0] - s[1];
				const float sharpBG = s[2] - s[1];
				maxRouteChromaShift = (std::max)(maxRouteChromaShift, std::fabs((g[0] - g[1]) - sharpRG));
				maxRouteChromaShift = (std::max)(maxRouteChromaShift, std::fabs((g[2] - g[1]) - sharpBG));

				// Mandatory in-test negative control on the exact same input: naive per-channel RGB lerp alters chroma!
				float naive[3];
				for (int c = 0; c < 3; ++c)
				{
					naive[c] = s[c] + (1.0f - cfg.wBase) * (f[c] - s[c]);
					maxNaiveVsRouteDiff = (std::max)(maxNaiveVsRouteDiff, std::fabs(naive[c] - g[c]));
				}
				maxNaiveChromaShift = (std::max)(maxNaiveChromaShift, std::fabs((naive[0] - naive[1]) - sharpRG));
				maxNaiveChromaShift = (std::max)(maxNaiveChromaShift, std::fabs((naive[2] - naive[1]) - sharpBG));
			}

			Assert::IsTrue(maxNaiveChromaShift > 0.005f,
				(L"negative control: naive per-channel RGB lerp must alter sharp chroma (R-G / B-G), maxShift=" + std::to_wstring(maxNaiveChromaShift)).c_str());
			Assert::IsTrue(maxNaiveVsRouteDiff > 0.005f,
				(L"negative control: naive per-channel RGB lerp must diverge from luma-only Route4k RGB output, maxDiff=" + std::to_wstring(maxNaiveVsRouteDiff)).c_str());
			Assert::IsTrue(maxRouteChromaShift <= 1e-5f,
				(L"Route4k RGB blend must preserve sharp chroma (R-G / B-G) within f32 rounding, maxShift=" + std::to_wstring(maxRouteChromaShift)).c_str());
			Assert::IsTrue(maxBlendRgbErr <= 1e-5f,
				(L"Route4k RGB output diverged from HybridBlend::BlendRgb: maxErr=" + std::to_wstring(maxBlendRgbErr)).c_str());
			Assert::IsTrue(maxAlphaErr <= 1e-5f,
				(L"Route4k RGB output altered alpha: maxErr=" + std::to_wstring(maxAlphaErr)).c_str());
		}

		// POD2-M8 regression test (WARP): default Config::wBase=0.5 engages HybridBlend (not sharpOnly),
		// edgeTerm/grainTerm/motionTerm feed hb_weight in GPU compute, and Status() honestly reports static e/g/m.
		BEGIN_TEST_METHOD_ATTRIBUTE(DefaultWBaseAndStaticEdgeGrainMotionTermsEngageHybridBlend)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DefaultWBaseAndStaticEdgeGrainMotionTermsEngageHybridBlend)
		{
			Route4k::Config defaultCfg;
			Assert::AreEqual(0.5f, defaultCfg.wBase, 1e-6f,
				L"POD2-M8: default Config::wBase must be 0.5 (not 1.0 which bypassed HybridBlend)");

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 32, sh = 32, dw = 64, dh = 64;
			std::vector<float> srcPx(static_cast<size_t>(sw) * sh, 0.25f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					srcPx[static_cast<size_t>(y) * sw + x] = ((x / 2 + y / 2) & 1) ? 0.85f : 0.15f;

			pl_fmt r32f = pl_find_named_fmt(gpu, "r32f");
			Assert::IsNotNull(r32f);
			pl_tex_params sp{};
			sp.w = sw; sp.h = sh; sp.format = r32f; sp.sampleable = true; sp.initial_data = srcPx.data();
			TexGuard srcTex(gpu, pl_tex_create(gpu, &sp));
			Assert::IsNotNull(srcTex.tex);

			pl_frame srcFrame{};
			srcFrame.num_planes = 1;
			srcFrame.planes[0].texture = srcTex.tex;
			srcFrame.planes[0].components = 1;
			srcFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			srcFrame.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			auto runWith = [&](const Route4k::Config& c, std::string& outStatus) -> std::vector<float>
			{
				const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, c);
				Assert::IsTrue(plan.shouldRun);
				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame outF{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, srcFrame, plan, c, outF, 0),
					Wide("Route4k::Apply failed: " + mod.LastError()).c_str());
				outStatus = mod.Status();
				std::vector<float> got;
				Assert::IsTrue(DownloadFloats(gpu, outF.planes[0].texture, got));
				return got;
			};

			Route4k::Config sharpCfg;
			sharpCfg.mode = Route4k::Mode::Always4k;
			sharpCfg.wBase = 1.0f;
			std::string sharpStatus;
			const std::vector<float> sharpOut = runWith(sharpCfg, sharpStatus);

			Route4k::Config safeCfg;
			safeCfg.mode = Route4k::Mode::Always4k;
			safeCfg.wBase = 0.0f;
			std::string safeStatus;
			const std::vector<float> safeOut = runWith(safeCfg, safeStatus);

			Route4k::Config weightedCfg;
			weightedCfg.mode = Route4k::Mode::Always4k;
			weightedCfg.wBase = 0.8f;
			weightedCfg.edgeTerm = 0.25f;
			weightedCfg.grainTerm = 0.75f;
			weightedCfg.motionTerm = 0.5f;
			std::string weightedStatus;
			const std::vector<float> weightedOut = runWith(weightedCfg, weightedStatus);

			Assert::IsTrue(weightedStatus.find("blend") != std::string::npos &&
				weightedStatus.find("static e/g/m") != std::string::npos,
				(L"POD2-M8: Status() must honestly report blend + static e/g/m, got: " + Wide(weightedStatus)).c_str());

			HybridBlend::Terms t;
			t.wBase = weightedCfg.wBase;
			t.edge = weightedCfg.edgeTerm;
			t.grain = weightedCfg.grainTerm;
			t.motion = weightedCfg.motionTerm;
			const float expectedW = HybridBlend::Weight(t);   // 0.8 * 0.75 * 0.75 * 0.5 = 0.225
			float maxErr = 0.0f, maxVsSharp = 0.0f;
			for (size_t i = 0; i < weightedOut.size(); ++i)
			{
				const float want = HybridBlend::BlendLuma(sharpOut[i], safeOut[i], expectedW);
				maxErr = (std::max)(maxErr, std::fabs(weightedOut[i] - want));
				maxVsSharp = (std::max)(maxVsSharp, std::fabs(weightedOut[i] - sharpOut[i]));
			}
			Assert::IsTrue(maxErr <= 1e-5f,
				(L"POD2-M8: GPU weighted Route4k blend must match HybridBlend::Weight(wBase,e,g,m), maxErr=" + std::to_wstring(maxErr)).c_str());
			Assert::IsTrue(maxVsSharp > 0.02f,
				L"POD2-M8 negative control: edge/grain/motion terms must move output strictly away from sharp-only branch");
		}

		// S3-H2 (1): Active crop clamping (CROP_CLAMP_BODY) on BOTH 2-plane (NV12/P010) and 3-plane (YUV420P)
		// letterbox frames scales out.crop accurately and eliminates Lanczos-3 bar-border ringing; paired with
		// a same-input full-crop negative control proving Lanczos-3 rings across the bar step when unclamped.
		BEGIN_TEST_METHOD_ATTRIBUTE(ActiveCropClampingPreventsBarRingingOnTwoAndThreePlaneYuv)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ActiveCropClampingPreventsBarRingingOnTwoAndThreePlaneYuv)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 48, dw = 128, dh = 96;
			const int cw = sw / 2, ch = sh / 2, dcw = dw / 2, dch = dh / 2;

			std::vector<uint16_t> lumaRaw(static_cast<size_t>(sw) * sh, 0u);
			for (int y = 0; y < sh; ++y)
			{
				const uint16_t code = (y >= 8 && y < 40) ? static_cast<uint16_t>(std::lround(0.90 * 65535.0)) : 0u;
				for (int x = 0; x < sw; ++x)
					lumaRaw[static_cast<size_t>(y) * sw + x] = code;
			}
			std::vector<uint16_t> uvRaw(static_cast<size_t>(cw) * ch * 2u, 0u);
			std::vector<uint16_t> cbRaw(static_cast<size_t>(cw) * ch, 0u);
			std::vector<uint16_t> crRaw(static_cast<size_t>(cw) * ch, 0u);
			for (int y = 0; y < ch; ++y)
			{
				const bool active = (y >= 4 && y < 20);
				const uint16_t cb = static_cast<uint16_t>(std::lround((active ? 0.80 : 0.50) * 65535.0));
				const uint16_t cr = static_cast<uint16_t>(std::lround((active ? 0.25 : 0.50) * 65535.0));
				for (int x = 0; x < cw; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * cw + x;
					uvRaw[idx * 2u + 0] = cb;
					uvRaw[idx * 2u + 1] = cr;
					cbRaw[idx] = cb;
					crRaw[idx] = cr;
				}
			}

			pl_tex_params lp{};
			lp.w = sw; lp.h = sh; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaRaw.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &lp));
			pl_tex_params uvp{};
			uvp.w = cw; uvp.h = ch; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true; uvp.initial_data = uvRaw.data();
			TexGuard uvTex(gpu, pl_tex_create(gpu, &uvp));
			pl_tex_params cbp = lp;
			cbp.w = cw; cbp.h = ch; cbp.initial_data = cbRaw.data();
			TexGuard cbTex(gpu, pl_tex_create(gpu, &cbp));
			pl_tex_params crp = cbp;
			crp.initial_data = crRaw.data();
			TexGuard crTex(gpu, pl_tex_create(gpu, &crp));
			Assert::IsTrue(yTex.tex && uvTex.tex && cbTex.tex && crTex.tex);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 1.0f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.0f;   // zero antiringing so unclamped Lanczos-3 rings strongly across the bar step
			cfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			for (const int numPlanes : { 2, 3 })
			{
				pl_frame src{};
				src.num_planes = numPlanes;
				src.planes[0].texture = yTex.tex;
				src.planes[0].components = 1;
				src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				if (numPlanes == 2)
				{
					src.planes[1].texture = uvTex.tex;
					src.planes[1].components = 2;
					src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
					src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
					src.planes[1].shift_x = -0.5f;
				}
				else
				{
					src.planes[1].texture = cbTex.tex;
					src.planes[1].components = 1;
					src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
					src.planes[1].shift_x = -0.5f;
					src.planes[2].texture = crTex.tex;
					src.planes[2].components = 1;
					src.planes[2].component_mapping[0] = PL_CHANNEL_CR;
					src.planes[2].shift_x = -0.5f;
				}
				src.crop = { 0.0f, 8.0f, static_cast<float>(sw), 40.0f };

				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0),
					Wide("Route4k crop-clamp Apply failed: " + mod.LastError()).c_str());
				Assert::AreEqual(0.0f, out.crop.x0, 1e-5f);
				Assert::AreEqual(16.0f, out.crop.y0, 1e-5f);
				Assert::AreEqual(static_cast<float>(dw), out.crop.x1, 1e-5f);
				Assert::AreEqual(80.0f, out.crop.y1, 1e-5f);

				std::vector<float> gotY;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, gotY));
				float maxActiveYErr = 0.0f;
				for (int y = 16; y < 80; ++y)
					for (int x = 0; x < dw; ++x)
						maxActiveYErr = (std::max)(maxActiveYErr, std::fabs(gotY[static_cast<size_t>(y) * dw + x] - 0.90f));
				Assert::IsTrue(maxActiveYErr <= 2e-4f,
					(L"CROP_CLAMP_BODY must prevent bar ringing into active luma (maxErr=" + std::to_wstring(maxActiveYErr) + L")").c_str());

				if (numPlanes == 2)
				{
					std::vector<float> gotUv;
					Assert::IsTrue(DownloadFloatComponents(gpu, out.planes[1].texture, 2, gotUv));
					for (int cy = 8; cy < 40; ++cy)
						for (int cx = 0; cx < dcw; ++cx)
						{
							const size_t idx = (static_cast<size_t>(cy) * dcw + cx) * 2u;
							Assert::IsTrue(std::fabs(gotUv[idx + 0] - 0.80f) <= 2e-4f && std::fabs(gotUv[idx + 1] - 0.25f) <= 2e-4f);
						}
				}
				else
				{
					Assert::AreEqual(dcw, out.planes[1].texture->params.w);
					Assert::AreEqual(dch, out.planes[1].texture->params.h);
					Assert::AreEqual(dcw, out.planes[2].texture->params.w);
					Assert::AreEqual(dch, out.planes[2].texture->params.h);
					std::vector<float> gotCb, gotCr;
					Assert::IsTrue(DownloadFloats(gpu, out.planes[1].texture, gotCb));
					Assert::IsTrue(DownloadFloats(gpu, out.planes[2].texture, gotCr));
					for (int cy = 8; cy < 40; ++cy)
						for (int cx = 0; cx < dcw; ++cx)
						{
							const size_t idx = static_cast<size_t>(cy) * dcw + cx;
							Assert::IsTrue(std::fabs(gotCb[idx] - 0.80f) <= 2e-4f && std::fabs(gotCr[idx] - 0.25f) <= 2e-4f);
						}
				}

				// Mandatory same-input negative control: full-frame crop {0, 0, sw, sh} leaves bars unclamped -> Lanczos-3 rings!
				pl_frame unclampedSrc = src;
				unclampedSrc.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				pl_frame unclampedOut{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, unclampedSrc, plan, cfg, unclampedOut, 1));
				std::vector<float> unclampedY;
				Assert::IsTrue(DownloadFloats(gpu, unclampedOut.planes[0].texture, unclampedY));
				float maxUnclampedRing = 0.0f;
				for (int y = 16; y < 24; ++y)
					for (int x = 8; x < dw - 8; ++x)
						maxUnclampedRing = (std::max)(maxUnclampedRing, std::fabs(unclampedY[static_cast<size_t>(y) * dw + x] - 0.90f));
				Assert::IsTrue(maxUnclampedRing > 0.03f,
					(L"negative control: unclamped Lanczos-3 must ring across the black letterbox bar border, maxRing=" +
						std::to_wstring(maxUnclampedRing)).c_str());
			}
		}

		// S3-H2 (2): One-axis GPU upscale (H-only 64x96 -> 128x96 and V-only 128x48 -> 128x96) routes through safeFilter,
		// does NOT engage the static-hybrid-weights Fallback(), and preserves 1-px Nyquist stripes on the 1:1 axis untouched.
		BEGIN_TEST_METHOD_ATTRIBUTE(OneAxisGpuUpscaleUsesSafeFilterReleasesFallbackAndPreservesNyquist)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OneAxisGpuUpscaleUsesSafeFilterReleasesFallbackAndPreservesNyquist)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();
			pl_fmt r32f = pl_find_named_fmt(gpu, "r32f");
			Assert::IsNotNull(r32f);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.75f;   // non-zero wBase, yet oneAxis forces safeOnly (staticWeightsActive == false)!
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.preferFloat32 = true;

			// Case A: H-only upscale (64x96 -> 128x96) with vertical 1-px Nyquist stripes (vary in Y only).
			{
				const int sw = 64, sh = 96, dw = 128, dh = 96;
				std::vector<float> srcPx(static_cast<size_t>(sw) * sh);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
						srcPx[static_cast<size_t>(y) * sw + x] = (y & 1) ? 0.85f : 0.15f;

				pl_tex_params sp{};
				sp.w = sw; sp.h = sh; sp.format = r32f; sp.sampleable = true; sp.initial_data = srcPx.data();
				TexGuard srcTex(gpu, pl_tex_create(gpu, &sp));
				Assert::IsNotNull(srcTex.tex);

				pl_frame src{};
				src.num_planes = 1;
				src.planes[0].texture = srcTex.tex;
				src.planes[0].components = 1;
				src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
				Assert::IsTrue(plan.shouldRun && plan.oneAxis);

				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0));
				Assert::IsTrue(mod.Status().find("(safe,") != std::string::npos,
					Wide("one-axis Status() must report safe branch: " + mod.Status()).c_str());
				Assert::IsFalse(mod.Fallback().engaged,
					L"one-axis safeOnly GPU upscale must NOT engage static hybrid weights Fallback()");

				std::vector<float> got;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, got));
				for (int y = 0; y < dh; ++y)
				{
					const float want = (y & 1) ? 0.85f : 0.15f;
					for (int x = 0; x < dw; ++x)
						Assert::IsTrue(std::fabs(got[static_cast<size_t>(y) * dw + x] - want) <= 1e-4f,
							L"H-only upscale must preserve 1:1 vertical Nyquist stripes untouched");
				}
			}

			// Case B: V-only upscale (128x48 -> 128x96) with horizontal 1-px Nyquist stripes (vary in X only).
			{
				const int sw = 128, sh = 48, dw = 128, dh = 96;
				std::vector<float> srcPx(static_cast<size_t>(sw) * sh);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
						srcPx[static_cast<size_t>(y) * sw + x] = (x & 1) ? 0.82f : 0.18f;

				pl_tex_params sp{};
				sp.w = sw; sp.h = sh; sp.format = r32f; sp.sampleable = true; sp.initial_data = srcPx.data();
				TexGuard srcTex(gpu, pl_tex_create(gpu, &sp));
				Assert::IsNotNull(srcTex.tex);

				pl_frame src{};
				src.num_planes = 1;
				src.planes[0].texture = srcTex.tex;
				src.planes[0].components = 1;
				src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
				Assert::IsTrue(plan.shouldRun && plan.oneAxis);

				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0));
				Assert::IsTrue(mod.Status().find("(safe,") != std::string::npos);
				Assert::IsFalse(mod.Fallback().engaged);

				std::vector<float> got;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, got));
				for (int y = 0; y < dh; ++y)
					for (int x = 0; x < dw; ++x)
					{
						const float want = (x & 1) ? 0.82f : 0.18f;
						Assert::IsTrue(std::fabs(got[static_cast<size_t>(y) * dw + x] - want) <= 1e-4f,
							L"V-only upscale must preserve 1:1 horizontal Nyquist stripes untouched");
					}
			}
		}

		// S3-H2 (3): Independent analytical subsampled chroma-siting linear ramp (shift_x = -0.5 vs 0.0, zero ScalerPass
		// self-reference!), F16 FormatNote() when preferFloat32 = false, and 2-axis Fallback() engagement vs wBase = 0 release.
		BEGIN_TEST_METHOD_ATTRIBUTE(AnalyticalChromaSitingRampHalfFloatFormatNoteAndFallbackContract)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnalyticalChromaSitingRampHalfFloatFormatNoteAndFallbackContract)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 48, dw = 128, dh = 96;
			const int cw = sw / 2, ch = sh / 2, dcw = dw / 2, dch = dh / 2;

			std::vector<float> lumaSrc(static_cast<size_t>(sw) * sh, 0.5f);
			pl_fmt r32f = pl_find_named_fmt(gpu, "r32f");
			pl_fmt rg32f = pl_find_named_fmt(gpu, "rg32f");
			Assert::IsTrue(r32f != nullptr && rg32f != nullptr);

			pl_tex_params lp{};
			lp.w = sw; lp.h = sh; lp.format = r32f; lp.sampleable = true; lp.initial_data = lumaSrc.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &lp));
			Assert::IsNotNull(yTex.tex);

			// Physical continuous chroma field C(X_norm, Y_norm) = 0.15 + 0.60 * (X / sw) + 0.20 * (Y / sh).
			// In libplacebo's siting model, input chroma texel (cx, cy) sits at luma position (2*(cx + 0.5) + shift_x, 2*(cy + 0.5) + shift_y);
			// after 2x edge-aligned resample, output chroma texel (ox, oy) sits at output luma position (2*(ox + 0.5) + out_shift_x, 2*(oy + 0.5) + out_shift_y).
			for (const float shiftX : { -0.5f, 0.0f })
			{
				const float shiftY = (shiftX < 0.0f) ? -0.5f : 0.0f;
				std::vector<float> chromaIn(static_cast<size_t>(cw) * ch * 2u, 0.0f);
				for (int cy = 0; cy < ch; ++cy)
					for (int cx = 0; cx < cw; ++cx)
					{
						const double lumaX = 2.0 * (static_cast<double>(cx) + 0.5) + shiftX;
						const double lumaY = 2.0 * (static_cast<double>(cy) + 0.5) + shiftY;
						const size_t idx = (static_cast<size_t>(cy) * cw + cx) * 2u;
						chromaIn[idx + 0] = static_cast<float>(0.15 + 0.60 * (lumaX / sw));
						chromaIn[idx + 1] = static_cast<float>(0.20 + 0.50 * (lumaY / sh));
					}
				pl_tex_params cp{};
				cp.w = cw; cp.h = ch; cp.format = rg32f; cp.sampleable = true; cp.initial_data = chromaIn.data();
				TexGuard cTex(gpu, pl_tex_create(gpu, &cp));
				Assert::IsNotNull(cTex.tex);

				pl_frame src{};
				src.num_planes = 2;
				src.planes[0].texture = yTex.tex;
				src.planes[0].components = 1;
				src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				src.planes[1].texture = cTex.tex;
				src.planes[1].components = 2;
				src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				src.planes[1].shift_x = shiftX;
				src.planes[1].shift_y = shiftY;
				src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				Route4k::Config cfg;
				cfg.mode = Route4k::Mode::Always4k;
				cfg.wBase = 0.5f;
				Assert::IsTrue(Route4k::ParseKernel("catmull_rom", cfg.sharpFilter));   // exact on linear ramps
				Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
				cfg.sharpAntiring = 0.0f;
				cfg.preferFloat32 = true;
				const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);

				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0));
				Assert::IsTrue(mod.Fallback().engaged && mod.Fallback().reason.find("static hybrid weights") != std::string::npos);

				std::vector<float> gotUv;
				Assert::IsTrue(DownloadFloatComponents(gpu, out.planes[1].texture, 2, gotUv));
				float maxAnalyticalErr = 0.0f;
				float maxWrongShiftErr = 0.0f;
				// 1.0 output-luma-px wrong siting control for both inputs:
				//   shiftX == -0.5f -> out.shift_x == -1.0f vs wrongShift == 0.0  (|delta| == 1.0 px)
				//   shiftX ==  0.0f -> out.shift_x ==  0.0f vs wrongShift == -1.0 (|delta| == 1.0 px)
				const double wrongShift = (shiftX < 0.0f) ? 0.0 : -1.0;
				const float expectedShiftDelta = static_cast<float>(
					0.60 * std::fabs(static_cast<double>(out.planes[1].shift_x) - wrongShift) / static_cast<double>(dw));
				for (int oy = 6; oy < dch - 6; ++oy)
					for (int ox = 6; ox < dcw - 6; ++ox)
					{
						const double outLumaX = 2.0 * (static_cast<double>(ox) + 0.5) + out.planes[1].shift_x;
						const double outLumaY = 2.0 * (static_cast<double>(oy) + 0.5) + out.planes[1].shift_y;
						const float wantCb = static_cast<float>(0.15 + 0.60 * (outLumaX / dw));
						const float wantCr = static_cast<float>(0.20 + 0.50 * (outLumaY / dh));
						const double wrongLumaX = 2.0 * (static_cast<double>(ox) + 0.5) + wrongShift;
						const float wrongCb = static_cast<float>(0.15 + 0.60 * (wrongLumaX / dw));
						const size_t idx = (static_cast<size_t>(oy) * dcw + ox) * 2u;
						maxAnalyticalErr = (std::max)(maxAnalyticalErr, std::fabs(gotUv[idx + 0] - wantCb));
						maxAnalyticalErr = (std::max)(maxAnalyticalErr, std::fabs(gotUv[idx + 1] - wantCr));
						maxWrongShiftErr = (std::max)(maxWrongShiftErr, std::fabs(gotUv[idx + 0] - wrongCb));
					}
				Assert::IsTrue(maxAnalyticalErr <= 2e-4f,
					(L"analytical chroma siting ramp error too high: " + std::to_wstring(maxAnalyticalErr)).c_str());
				Assert::IsTrue(maxWrongShiftErr >= 0.9f * expectedShiftDelta && maxWrongShiftErr > 3e-3f,
					L"negative control: 1-px mismatched chroma siting shift diverges from analytical ramp");
			}

			// F16 FormatNote() when preferFloat32 = false, and Fallback() release when wBase = 0.0f (safeOnly).
			{
				pl_frame src{};
				src.num_planes = 1;
				src.planes[0].texture = yTex.tex;
				src.planes[0].components = 1;
				src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				Route4k::Config f16Cfg;
				f16Cfg.mode = Route4k::Mode::Always4k;
				f16Cfg.wBase = 0.5f;
				f16Cfg.preferFloat32 = false;
				const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, f16Cfg);

				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame outF16{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, f16Cfg, outF16, 0),
					Wide("F16 Route4k::Apply failed: " + mod.LastError()).c_str());
				Assert::AreEqual(16, outF16.planes[0].texture->params.format->component_depth[0]);
				Assert::IsTrue(mod.FormatNote().find("route_4k blend: half float (f16 requested)") != std::string::npos,
					Wide("expected F16 FormatNote(), got: " + mod.FormatNote()).c_str());
				Assert::IsTrue(mod.Fallback().engaged);

				Route4k::Config safeOnlyCfg = f16Cfg;
				safeOnlyCfg.wBase = 0.0f;
				pl_frame outSafe{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, safeOnlyCfg, outSafe, 1));
				Assert::IsFalse(mod.Fallback().engaged, L"wBase=0.0f safeOnly must release static-weight Fallback()");
			}
		}
	};
}
