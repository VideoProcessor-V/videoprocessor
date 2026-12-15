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
// Mirror design (SW-SCALE S04 N6): the law-parity cases here compare the GPU blend with HybridBlend.h's CPU law, the SAME
// header the shaders' GLSL comes from, so a law change made in HybridBlend.h alone passes them. The law's absolute anchor is
// shared/tests/HybridBlendClosedFormTests.cpp (hand-computed w for fixed e / g / m, no mirror): GLSL == CPU here, CPU == hand
// value there.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/ChromaSiting.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
#include <VP-V/modules/motion/estimation/P3FieldFill.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/P10gFacts.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <VP-V/modules/input/source_analysis/regions/MeasureDomain.h>
#include <VP-V/modules/scaling/shared/ScalerPass.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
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
		if (!gpu || !tex || !tex->params.format || !tex->params.blit_src)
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

	// Read back a sampleable R32F texture that may lack PL_TEX blit_src (e.g., OwnerGpuDevice products).
	bool DownloadSampledR32F(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex, std::vector<float>& out)
	{
		if (!gpu || !dispatch || !tex || !tex->params.sampleable || tex->params.w <= 0 || tex->params.h <= 0)
			return false;
		const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
			static_cast<enum pl_fmt_caps>(PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
		if (!fmt)
			return false;
		pl_tex_params rp{};
		rp.w = tex->params.w;
		rp.h = tex->params.h;
		rp.format = fmt;
		rp.storable = true;
		rp.host_readable = true;
		TexGuard readable(gpu, pl_tex_create(gpu, &rp));
		if (!readable.tex)
			return false;
		pl_shader_desc desc[2]{};
		desc[0].desc.name = "src_t";
		desc[0].desc.type = PL_DESC_SAMPLED_TEX;
		desc[0].binding.object = tex;
		desc[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
		desc[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
		desc[1].desc.name = "dst_t";
		desc[1].desc.type = PL_DESC_STORAGE_IMG;
		desc[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
		desc[1].binding.object = readable.tex;
		pl_custom_shader cs{};
		cs.description = "Route4kTests: readback sampled r32f";
		cs.body = "ivec2 p = ivec2(gl_GlobalInvocationID.xy); ivec2 sz = imageSize(dst_t);\n"
			"if (p.x < sz.x && p.y < sz.y) imageStore(dst_t, p, vec4(texelFetch(src_t, p, 0).r, 0.0, 0.0, 1.0));\n";
		cs.input = PL_SHADER_SIG_NONE;
		cs.output = PL_SHADER_SIG_NONE;
		cs.descriptors = desc;
		cs.num_descriptors = 2;
		cs.compute = true;
		cs.compute_group_size[0] = 16;
		cs.compute_group_size[1] = 16;
		pl_shader sh = pl_dispatch_begin(dispatch);
		if (!pl_shader_custom(sh, &cs))
		{
			if (sh) pl_dispatch_abort(dispatch, &sh);
			return false;
		}
		pl_dispatch_compute_params cp{};
		cp.shader = &sh;
		cp.dispatch_size[0] = (rp.w + 15) / 16;
		cp.dispatch_size[1] = (rp.h + 15) / 16;
		cp.dispatch_size[2] = 1;
		if (!pl_dispatch_compute(dispatch, &cp))
		{
			if (sh) pl_dispatch_abort(dispatch, &sh);
			return false;
		}
		out.assign(static_cast<size_t>(rp.w) * rp.h, 0.0f);
		pl_tex_transfer_params dp{};
		dp.tex = readable.tex;
		dp.ptr = out.data();
		return pl_tex_download(gpu, &dp);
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
			const PipelineSlots::Info& chroma = PipelineSlots::Get(PipelineSlots::Id::ScalingChromaUpscale);
			const PipelineSlots::Info& shared = PipelineSlots::Get(PipelineSlots::Id::ScalingShared);

			Assert::AreEqual(std::string("scaling.route_4k"), std::string(route.name));
			Assert::IsTrue(route.status == PipelineSlots::Status::Built, L"scaling.route_4k must be graduated to Built");
			// CF-D item 2 (91 tail F 11-11; 115 SCALING 13; refs/104 U0): the 4K route runs after the chroma rebuild.
			Assert::AreEqual(125, route.order, L"scaling.route_4k designed order must be 125 (after scaling.chroma_upscale)");
			Assert::IsTrue(route.origin == PipelineSlots::Origin::Vp, L"scaling.route_4k must be Origin::Vp");
			Assert::IsTrue(route.hook == PipelineSlots::HookPoint::Prepass, L"scaling.route_4k runs at Prepass");
			Assert::IsTrue(route.order > rebase.order && rebase.order == 60,
				L"scaling.route_4k must run strictly after scaling.rebase (60)");
			Assert::IsTrue(route.order > restore.order && restore.order == 90,
				L"scaling.route_4k must run strictly after repair.texture_restore (90)");
			Assert::IsTrue(route.order > chroma.order && chroma.order == 120,
				L"scaling.route_4k must run strictly after scaling.chroma_upscale (120)");
			Assert::IsTrue(route.order < refine.order && refine.order == 127,
				L"scaling.route_4k must run strictly before scaling.refine (127)");
			Assert::IsTrue(shared.order == 129 && shared.hook == PipelineSlots::HookPoint::Host,
				L"scaling.shared (host placeholder) moves to 129, clear of the route (125) and refine (127)");
			Assert::IsTrue(route.order < output.order && output.order == 160,
				L"scaling.route_4k must run strictly before scaling.output (160)");
			Assert::IsTrue(EntranceSegment::StageFor(PipelineSlots::Id::ScalingRoute4k) == EntranceSegment::Stage::Route4k);
			Assert::IsTrue(EntranceSegment::Wired(EntranceSegment::Stage::Route4k),
				L"S3-B2: graduated Status::Built scaling.route_4k slot must be wired in EntranceSegment (not a no-op Placeholder)");
		}

		TEST_METHOD(OffSlotOffOriginalByteIdenticalAndZeroDeviceCost)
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

		BEGIN_TEST_METHOD_ATTRIBUTE(Step6BOriginalPathwayZeroDispatchAndKernelBlurInequalityCpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step6BOriginalPathwayZeroDispatchAndKernelBlurInequalityCpu)
		{
			// 1) OriginalPathway must keep Route4k completely off (0 dispatches, factor 1.0).
			Route4k::Config cfgOrig;
			cfgOrig.mode = Route4k::Mode::Always4k;
			const Route4k::PlanResult dOrig = Route4k::Plan(1920, 1080, 1920, 1080, 3840, 2160, false, true, true, cfgOrig);
			Assert::IsFalse(dOrig.shouldRun, L"OriginalPathway must keep Route4k::Plan inactive");

			Route4k::Module mod;
			Assert::AreEqual(0ull, mod.MotionDispatches(), L"Fresh Route4k::Module must issue 0 motion dispatches");

			// 2) Dilated Lanczos3 (blur = 8/7) vs cardinal Lanczos3 (EffectiveBlur = 1.0, libplacebo default blur = 0.0):
			const ScalerKernels::Spec dil = ScalerKernels::DilatedLanczos3AliasSafe();
			ScalerKernels::Spec card{};
			Assert::IsTrue(ScalerKernels::ParseToken("lanczos3", card));
			Assert::AreEqual(8.0 / 7.0, ScalerKernels::EffectiveBlur(dil), 1e-9);
			Assert::AreEqual(1.0, ScalerKernels::EffectiveBlur(card), 1e-9);
			const pl_filter_config fcDil = ScalerPass::FilterConfig(dil);
			const pl_filter_config fcCard = ScalerPass::FilterConfig(card);
			Assert::AreEqual(static_cast<float>(8.0 / 7.0), fcDil.blur, 1e-6f);
			Assert::AreEqual(0.0f, fcCard.blur, 1e-6f);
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

		// SC-18 (WARP GPU): 1-plane packed BT.709 YCbCr (AYUV/Y410) must blend ALL channels (rgbLumaOnly == 0),
		// whereas identical texels tagged PL_COLOR_SYSTEM_RGB blend luma-only (rgbLumaOnly == 1, preserving sharp chroma).
		BEGIN_TEST_METHOD_ATTRIBUTE(OnePlanePackedBt709YCbCrBlendsAllChannelsNotRgbLumaOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnePlanePackedBt709YCbCrBlendsAllChannelsNotRgbLumaOnly)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			Assert::IsNotNull(rgba32f);

			// Uniform luma-like channel 0 (0.50), sharp alternating step on channels 1 & 2 (0.20 vs 0.80) so
			// sharp (lanczos3) and safe (hermite) diverge strongly on channels 1 & 2 while channel 0 is constant.
			std::vector<float> px(static_cast<size_t>(sw) * sh * 4u, 1.0f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * sw + x) * 4u;
					const float step = (((x / 3) + (y / 3)) & 1) != 0 ? 0.80f : 0.20f;
					px[idx + 0] = 0.50f;
					px[idx + 1] = step;
					px[idx + 2] = 1.0f - step;
					px[idx + 3] = 1.0f;
				}
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = rgba32f; tp.sampleable = true; tp.initial_data = px.data();
			TexGuard srcTex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(srcTex.tex);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.5f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.0f;
			cfg.safeAntiring = 0.0f;
			cfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);

			auto runSys = [&](enum pl_color_system sys) {
				pl_frame src{};
				src.num_planes = 1;
				src.planes[0].texture = srcTex.tex;
				src.planes[0].components = 4;
				src.planes[0].component_mapping[0] = 0;
				src.planes[0].component_mapping[1] = 1;
				src.planes[0].component_mapping[2] = 2;
				src.planes[0].component_mapping[3] = 3;
				src.repr.sys = sys;
				src.repr.levels = PL_COLOR_LEVELS_FULL;
				src.color.primaries = PL_COLOR_PRIM_BT_709;
				src.color.transfer = PL_COLOR_TRC_BT_1886;
				src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0),
					Wide("Route4k::Apply packed 1-plane failed: " + mod.LastError()).c_str());
				std::vector<float> dl;
				Assert::IsTrue(DownloadFloatComponents(gpu, out.planes[0].texture, 4, dl));
				return dl;
			};

			const std::vector<float> ycbcrOut = runSys(PL_COLOR_SYSTEM_BT_709);
			const std::vector<float> rgbOut = runSys(PL_COLOR_SYSTEM_RGB);

			// Reference sharp and safe 4-channel outputs.
			ScalerPass::Module sharpRef, safeRef;
			ScalerGuard sg1(gpu, sharpRef), sg2(gpu, safeRef);
			const ScalerPass::Source spSrc = { srcTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			ScalerPass::Settings st;
			st.filter = cfg.sharpFilter; st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
			st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.0f;
			pl_tex sharpTex = nullptr, safeTex = nullptr;
			Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, sharpTex, 0));
			st.filter = cfg.safeFilter;
			Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, safeTex, 0));
			std::vector<float> sharpPx, safePx;
			Assert::IsTrue(DownloadFloatComponents(gpu, sharpTex, 4, sharpPx));
			Assert::IsTrue(DownloadFloatComponents(gpu, safeTex, 4, safePx));

			float maxYcbcrErr = 0.0f, maxRgbVsYcbcr = 0.0f;
			for (size_t i = 0; i < ycbcrOut.size(); i += 4u)
			{
				for (int c = 0; c < 3; ++c)
				{
					const float wantAll = HybridBlend::BlendLuma(sharpPx[i + c], safePx[i + c], cfg.wBase);
					maxYcbcrErr = (std::max)(maxYcbcrErr, std::fabs(ycbcrOut[i + c] - wantAll));
					maxRgbVsYcbcr = (std::max)(maxRgbVsYcbcr, std::fabs(rgbOut[i + c] - ycbcrOut[i + c]));
				}
			}
			Assert::IsTrue(maxYcbcrErr <= 1e-4f,
				(L"SC-18: 1-plane packed BT.709 YCbCr must blend all channels identically to BlendLuma, maxErr=" +
					std::to_wstring(maxYcbcrErr)).c_str());
			Assert::IsTrue(maxRgbVsYcbcr > 0.01f,
				(L"SC-18 negative control: PL_COLOR_SYSTEM_RGB on identical texels must run luma-only and diverge from packed YCbCr, maxDiff=" +
					std::to_wstring(maxRgbVsYcbcr)).c_str());
		}

		// SC-18 (WARP GPU): SameKernel with equal antiring collapses to single sharp pass and matches
		// 2-pass blended output bit-for-bit, while unequal antiring negative control keeps 2-pass blend.
		BEGIN_TEST_METHOD_ATTRIBUTE(SameKernelWithEqualAntiringCollapsesToSinglePass)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SameKernelWithEqualAntiringCollapsesToSinglePass)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			Assert::IsNotNull(r32f);
			std::vector<float> yIn(static_cast<size_t>(sw) * sh, 0.0f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yIn[static_cast<size_t>(y) * sw + x] = (x >= sw / 2) ? 0.85f : 0.15f;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = r32f; tp.sampleable = true; tp.initial_data = yIn.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(yTex.tex);

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = yTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			Route4k::Config sameCfg;
			sameCfg.mode = Route4k::Mode::Always4k;
			sameCfg.wBase = 0.5f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", sameCfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", sameCfg.safeFilter));
			sameCfg.sharpAntiring = 0.5f;
			sameCfg.safeAntiring = 0.5f;
			sameCfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, sameCfg);

			Route4k::Module mod;
			Route4kGuard guard(gpu, mod);
			pl_frame outSame{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, sameCfg, outSame, 0));
			Assert::IsFalse(mod.Fallback().engaged, L"SameKernel collapse must not engage static-weight Fallback()");

			// Independent single-pass ScalerPass reference must match bit-for-bit!
			ScalerPass::Module ref;
			ScalerGuard rg(gpu, ref);
			ScalerPass::Settings st;
			st.filter = sameCfg.sharpFilter; st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
			st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.5f;
			pl_tex refTex = nullptr;
			const ScalerPass::Source spSrc = { yTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			Assert::IsTrue(ref.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, refTex, 0));
			std::vector<float> gotSame, gotRef;
			Assert::IsTrue(DownloadFloats(gpu, outSame.planes[0].texture, gotSame));
			Assert::IsTrue(DownloadFloats(gpu, refTex, gotRef));
			float maxDiff = 0.0f;
			for (size_t i = 0; i < gotSame.size(); ++i)
				maxDiff = (std::max)(maxDiff, std::fabs(gotSame[i] - gotRef[i]));
			Assert::AreEqual(0.0f, maxDiff, 1e-6f, L"SC-18: SameKernel single-pass must match ScalerPass bit-for-bit");

			// Negative control: unequal antiring (0.0 vs 0.8) MUST NOT collapse (engages 2-pass blend & diverges!).
			Route4k::Config diffAr = sameCfg;
			diffAr.sharpAntiring = 0.0f;
			diffAr.safeAntiring = 0.8f;
			pl_frame outDiffAr{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, diffAr, outDiffAr, 1));
			Assert::IsTrue(mod.Fallback().engaged, L"SC-18 negative control: unequal antiring must run 2-pass blend");
			std::vector<float> gotDiffAr;
			Assert::IsTrue(DownloadFloats(gpu, outDiffAr.planes[0].texture, gotDiffAr));
			float maxArDelta = 0.0f;
			for (size_t i = 0; i < gotSame.size(); ++i)
				maxArDelta = (std::max)(maxArDelta, std::fabs(gotDiffAr[i] - gotSame[i]));
			Assert::IsTrue(maxArDelta > 1e-3f, L"SC-18 negative control: unequal antiring blend must diverge from ar=0.5 single pass");
		}

		// C2-H2 / C2-M4 (WARP GPU): W6 entrance-ahead alternating sequence (A=10 -> ahead B=11 -> repeat A=10
		// -> A=11 -> ahead B=12 -> repeat A=11) must preserve per-sequence motion history without resetting,
		// reuse cached slot on repeat, honour cut=true reset negative control, and forward refinedBlockPx.
		BEGIN_TEST_METHOD_ATTRIBUTE(W6EntranceAheadUpdateMotionDoesNotClobberActiveFrameHistory)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(W6EntranceAheadUpdateMotionDoesNotClobberActiveFrameHistory)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			const int bw = sw / 16, bh = sh / 16;
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r32f && rgba32f);

			std::vector<float> yIn(static_cast<size_t>(sw) * sh, 0.5f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yIn[static_cast<size_t>(y) * sw + x] = (((x / 2) + (y / 2)) & 1) ? 0.75f : 0.25f;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = r32f; tp.sampleable = true; tp.initial_data = yIn.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &tp));

			std::vector<float> fieldFast(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			std::vector<float> fieldSteady(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (int by = 0; by < bh; ++by)
				for (int bx = 0; bx < bw; ++bx)
				{
					const size_t i = (static_cast<size_t>(by) * bw + bx) * 4u;
					fieldFast[i + 0] = (bx < bw / 2) ? 0.0f : 12.0f;
					fieldFast[i + 2] = 1.0f;
					fieldSteady[i + 2] = 1.0f;
				}
			pl_tex_params fp{};
			fp.w = bw; fp.h = bh; fp.format = rgba32f; fp.sampleable = true;
			fp.initial_data = fieldFast.data();
			TexGuard fastTex(gpu, pl_tex_create(gpu, &fp));
			fp.initial_data = fieldSteady.data();
			TexGuard steadyTex(gpu, pl_tex_create(gpu, &fp));
			float trustVal = 1.0f;
			pl_tex_params trp{};
			trp.w = 1; trp.h = 1; trp.format = r32f; trp.sampleable = true; trp.initial_data = &trustVal;
			TexGuard trustTex(gpu, pl_tex_create(gpu, &trp));

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = yTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.8f;
			cfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);

			Route4k::Module mod;
			Route4kGuard guard(gpu, mod);
			auto step = [&](uint64_t seq, pl_tex field, bool cut, int slot) {
				Route4k::Terms terms;
				terms.field = field;
				terms.frameTrust = trustTex.tex;
				terms.sequence = seq;
				terms.cut = cut;
				terms.motionStrength = 1.0f;
				terms.motionFloor = 0.25f;
				terms.motionSmoothMs = 250.0f;
				terms.refinedBlockPx = 8;
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, slot, terms));
				return out;
			};

			// Frame A=10 (first -> reset), then EntranceOnce ahead B=11 (smooths from 10 -> no reset!).
			step(10, fastTex.tex, false, 0);
			Assert::IsTrue(mod.LastMotionWasReset(), L"first frame seq=10 initializes motion map");
			Assert::AreEqual(1ull, mod.MotionDispatches());

			step(11, steadyTex.tex, false, 1);
			Assert::IsFalse(mod.LastMotionWasReset(), L"ahead B=11 must smooth from A=10 without reset");
			Assert::AreEqual(2ull, mod.MotionDispatches());

			// Repeat A=10 (de-judder interpolation repeat): MUST hit cache (0 new dispatches, no reset)!
			step(10, fastTex.tex, false, 0);
			Assert::IsFalse(mod.LastMotionWasReset(), L"repeat A=10 must not reset motion history");
			Assert::AreEqual(2ull, mod.MotionDispatches(), L"repeat A=10 must reuse cached seq=10 motion map");

			// Advance to A=11 (already computed ahead): hits cache, 0 new dispatches!
			step(11, steadyTex.tex, false, 0);
			Assert::AreEqual(2ull, mod.MotionDispatches(), L"A=11 must reuse ahead-computed seq=11 motion map");

			// Ahead B=12 -> smooths from 11 without reset!
			step(12, steadyTex.tex, false, 1);
			Assert::IsFalse(mod.LastMotionWasReset(), L"ahead B=12 must smooth from A=11 without reset");
			Assert::AreEqual(3ull, mod.MotionDispatches());

			// Repeat A=11: hits cache (seq 11 still alive in 3-slot ring alongside 10 and 12)!
			step(11, steadyTex.tex, false, 0);
			Assert::AreEqual(3ull, mod.MotionDispatches(), L"repeat A=11 must reuse cached seq=11 motion map");

			// Negative control 1: cut=true on seq=13 MUST trigger a fresh reset!
			step(13, fastTex.tex, true, 0);
			Assert::IsTrue(mod.LastMotionWasReset(), L"negative control: cut=true must reset motion map");
			Assert::AreEqual(4ull, mod.MotionDispatches());

			// HIGH #4 negative control 2: sequence == 0 MUST NEVER cache or poison slot 0 — two consecutive
			// sequence == 0 calls with distinct motion fields must BOTH dispatch with reset=true and change output!
			{
				Route4k::Module modSeq0;
				Route4kGuard guard0(gpu, modSeq0);
				auto runSeq0 = [&](pl_tex fTex) -> std::vector<float> {
					Route4k::Terms terms;
					terms.field = fTex;
					terms.frameTrust = trustTex.tex;
					terms.sequence = 0;
					terms.cut = false;
					terms.deliveredW = sw;
					terms.deliveredH = sh;
					terms.motionStrength = 1.0f;
					terms.motionFloor = 0.0f;
					terms.motionSpeedLo = 0.05f;
					terms.motionSpeedHi = 0.10f;
					terms.motionSmoothMs = 250.0f;
					pl_frame out{};
					Assert::IsTrue(modSeq0.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, terms));
					std::vector<float> px;
					Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
					return px;
				};
				const std::vector<float> outFast = runSeq0(fastTex.tex);
				Assert::IsTrue(modSeq0.LastMotionWasReset() && modSeq0.MotionDispatches() == 1ull,
					L"HIGH #4: first sequence==0 call must dispatch fresh motion map");
				const std::vector<float> outSteady = runSeq0(steadyTex.tex);
				Assert::IsTrue(modSeq0.LastMotionWasReset() && modSeq0.MotionDispatches() == 2ull,
					L"HIGH #4: second sequence==0 call must NOT hit cached slot 0");
				float maxSeq0Diff = 0.0f;
				for (size_t i = 0; i < outFast.size(); ++i)
					maxSeq0Diff = (std::max)(maxSeq0Diff, std::fabs(outFast[i] - outSteady[i]));
				Assert::IsTrue(maxSeq0Diff > 1e-3f,
					L"HIGH #4: sequence==0 with new motion field must update output (not reuse frame 1 forever)");
			}

			// HIGH #4 negative control 3: cut=true on an already-cached sequence s MUST invalidate the stale pre-cut
			// slot so a subsequent repeat (!cut) of sequence s returns the post-cut map (never stale pre-cut!).
			{
				Route4k::Module modCut;
				Route4kGuard guardCut(gpu, modCut);
				auto runSeq = [&](uint64_t seq, pl_tex fTex, bool cut) -> std::vector<float> {
					Route4k::Terms terms;
					terms.field = fTex;
					terms.frameTrust = trustTex.tex;
					terms.sequence = seq;
					terms.cut = cut;
					terms.deliveredW = sw;
					terms.deliveredH = sh;
					terms.motionStrength = 1.0f;
					terms.motionFloor = 0.0f;
					terms.motionSpeedLo = 0.05f;
					terms.motionSpeedHi = 0.10f;
					terms.motionSmoothMs = 250.0f;
					pl_frame out{};
					Assert::IsTrue(modCut.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, terms));
					std::vector<float> px;
					Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
					return px;
				};
				const std::vector<float> preCut = runSeq(20, fastTex.tex, false);
				(void)runSeq(21, steadyTex.tex, false);
				const std::vector<float> postCut = runSeq(20, steadyTex.tex, true);
				Assert::IsTrue(modCut.LastMotionWasReset(), L"HIGH #4: same-seq cut=true must reset");
				const std::vector<float> repeatAfterCut = runSeq(20, fastTex.tex, false);
				Assert::AreEqual(3ull, modCut.MotionDispatches(), L"HIGH #4: repeat after same-seq cut hits post-cut slot");
				float errVsPost = 0.0f, diffVsPre = 0.0f;
				for (size_t i = 0; i < postCut.size(); ++i)
				{
					errVsPost = (std::max)(errVsPost, std::fabs(repeatAfterCut[i] - postCut[i]));
					diffVsPre = (std::max)(diffVsPre, std::fabs(repeatAfterCut[i] - preCut[i]));
				}
				Assert::IsTrue(errVsPost <= 1e-6f && diffVsPre > 1e-3f,
					L"HIGH #4: repeat after same-seq cut=true must return post-cut map, never stale pre-cut slot");
			}
		}

		// C2-H4 / SC-18 (WARP GPU): non-vacuous GPU verification of live P10g + H1 hb_grain_slope() on
		// PL_COLOR_TRC_PQ and PL_COLOR_TRC_BT_1886 — matches HybridBlend::GrainDomainSlope + GrainBlockTerm + BlendLuma
		// within float32 tolerance and diverges strongly from a slope = 1.0 no-op negative control!
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveP10gGrainSlopeConvertsPqAndBt1886NonVacuouslyOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveP10gGrainSlopeConvertsPqAndBt1886NonVacuouslyOnGpu)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			const int bw = sw / 16, bh = sh / 16;
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r32f && rgba32f);

			// Uniform PQ ~200-nit carrier (0.58) plus small +/-0.04 2x2 modulation so sharp vs safe diverge
			// while local luma stays tightly around 0.58 (PQ slope ~3.1 != 1.0!).
			std::vector<float> yIn(static_cast<size_t>(sw) * sh, 0.58f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yIn[static_cast<size_t>(y) * sw + x] = (((x / 2) + (y / 2)) & 1) ? 0.62f : 0.54f;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = r32f; tp.sampleable = true; tp.initial_data = yIn.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &tp));

			// N_b = 16.0 (10-bit sigma = 4 -> unscaled 8-bit energy = 3.558 -> g_noop ~ 0.90; with PQ slope ~3.1,
			// scaled energy ~11.0 > grainHi=8 -> g_pq = 0.40, huge 0.50 weight shift!).
			std::vector<float> p10gData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				p10gData[i * 4u + 0u] = 16.0f;
				p10gData[i * 4u + 3u] = 1.0f;
			}
			pl_tex_params gp{};
			gp.w = bw; gp.h = bh; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = p10gData.data();
			TexGuard p10gTex(gpu, pl_tex_create(gpu, &gp));
			Assert::IsTrue(yTex.tex && p10gTex.tex);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 1.0f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.0f;
			cfg.safeAntiring = 0.0f;
			cfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);

			// Reference sharp and safe outputs.
			ScalerPass::Module sharpRef, safeRef;
			ScalerGuard sg1(gpu, sharpRef), sg2(gpu, safeRef);
			const ScalerPass::Source spSrc = { yTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			ScalerPass::Settings st;
			st.filter = cfg.sharpFilter; st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
			st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.0f;
			pl_tex sharpTex = nullptr, safeTex = nullptr;
			Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, sharpTex, 0));
			st.filter = cfg.safeFilter;
			Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, safeTex, 0));
			std::vector<float> sharpPx, safePx;
			Assert::IsTrue(DownloadFloats(gpu, sharpTex, sharpPx));
			Assert::IsTrue(DownloadFloats(gpu, safeTex, safePx));

			auto verifyTrc = [&](enum pl_color_transfer trc, float minSlopeNoopDivergence) {
				pl_frame src{};
				src.num_planes = 1;
				src.planes[0].texture = yTex.tex;
				src.planes[0].components = 1;
				src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				src.repr.sys = PL_COLOR_SYSTEM_BT_709;
				src.repr.levels = PL_COLOR_LEVELS_FULL;
				src.color.primaries = (trc == PL_COLOR_TRC_PQ) ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709;
				src.color.transfer = trc;
				src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				Route4k::Terms terms;
				terms.p10gTex = p10gTex.tex;
				terms.grainLo = 2.0f;
				terms.grainHi = 8.0f;
				terms.grainFloor = 0.4f;
				terms.p10gCodeToEightBit = 255.0f / 1023.0f;
				terms.p10gBlockPx = 16;

				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, terms));
				std::vector<float> gotPx;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, gotPx));

				const VpMeasure::GuardTransferParams gt = VpMeasure::GuardTransfer(src.color);
				const float p10gScale = AdaptiveDownscale::kEdgeEnergyPerSigma * terms.p10gCodeToEightBit;
				float maxParityErr = 0.0f, maxNoopDiff = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						const float slope = HybridBlend::GrainDomainSlope(2.0f, gt.mode, gt.a, gt.b, gt.g, static_cast<double>(safePx[i]));
						const float gExpected = HybridBlend::GrainBlockTerm(16.0f, 2.0f, 8.0f, 0.4f, p10gScale * slope);
						const float gNoop = HybridBlend::GrainBlockTerm(16.0f, 2.0f, 8.0f, 0.4f, p10gScale * 1.0f);
						const float want = HybridBlend::BlendLuma(sharpPx[i], safePx[i], gExpected);
						const float noop = HybridBlend::BlendLuma(sharpPx[i], safePx[i], gNoop);
						maxParityErr = (std::max)(maxParityErr, std::fabs(gotPx[i] - want));
						maxNoopDiff = (std::max)(maxNoopDiff, std::fabs(gotPx[i] - noop));
					}
				Assert::IsTrue(maxParityErr <= 2e-4f,
					(L"C2-H4: GPU hb_grain_slope parity error too large: " + std::to_wstring(maxParityErr)).c_str());
				Assert::IsTrue(maxNoopDiff > minSlopeNoopDivergence,
					(L"C2-H4 negative control: GPU hb_grain_slope must diverge from slope=1.0 no-op, maxDiff=" +
						std::to_wstring(maxNoopDiff)).c_str());
			};

			verifyTrc(PL_COLOR_TRC_PQ, 2e-3f);
			verifyTrc(PL_COLOR_TRC_BT_1886, 2e-4f);

			// HIGH #4 negative control 4: PL_COLOR_LEVELS_LIMITED Y ([64/1023, 940/1023] -> [0, 1]) MUST be
			// un-ranged before hb_grain_slope(y_ref) so PQ near black/mid-low matches full-range slope at the
			// equivalent normalized luma (and diverges from raw limited Y without un-ranging!).
			{
				// Choose full-range PQ y_full = 0.20 (low PQ slope differs strongly from raw limited y_lim = (64 + 0.20*876)/1023 = 0.2338).
				const float yLimLo = (64.0f + 0.16f * 876.0f) / 1023.0f;
				const float yLimHi = (64.0f + 0.24f * 876.0f) / 1023.0f;
				std::vector<float> yLimIn(static_cast<size_t>(sw) * sh, 0.0f);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
						yLimIn[static_cast<size_t>(y) * sw + x] = (((x / 2) + (y / 2)) & 1) ? yLimHi : yLimLo;
				pl_tex_params ltp{};
				ltp.w = sw; ltp.h = sh; ltp.format = r32f; ltp.sampleable = true; ltp.initial_data = yLimIn.data();
				TexGuard yLimTex(gpu, pl_tex_create(gpu, &ltp));
				Assert::IsNotNull(yLimTex.tex);

				ScalerPass::Module sLimRef, fLimRef;
				ScalerGuard sgL1(gpu, sLimRef), sgL2(gpu, fLimRef);
				const ScalerPass::Source spLim = { yLimTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				ScalerPass::Settings ls = st;
				ls.filter = cfg.sharpFilter;
				pl_tex sLimTex = nullptr, fLimTex = nullptr;
				Assert::IsTrue(sLimRef.Apply(gpu, dev.dispatch, spLim, dw, dh, ls, sLimTex, 0));
				ls.filter = cfg.safeFilter;
				Assert::IsTrue(fLimRef.Apply(gpu, dev.dispatch, spLim, dw, dh, ls, fLimTex, 0));
				std::vector<float> sLimPx, fLimPx;
				Assert::IsTrue(DownloadFloats(gpu, sLimTex, sLimPx));
				Assert::IsTrue(DownloadFloats(gpu, fLimTex, fLimPx));

				pl_frame srcLim{};
				srcLim.num_planes = 1;
				srcLim.planes[0].texture = yLimTex.tex;
				srcLim.planes[0].components = 1;
				srcLim.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				srcLim.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
				srcLim.repr.levels = PL_COLOR_LEVELS_LIMITED;
				srcLim.repr.bits.color_depth = 10;
				srcLim.repr.bits.sample_depth = 10;
				srcLim.color.primaries = PL_COLOR_PRIM_BT_2020;
				srcLim.color.transfer = PL_COLOR_TRC_PQ;
				srcLim.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				// N_b = 25.0 (sigma_10 = 5 -> unscaled 8-bit energy = 4.447; with PQ slope ~1.01 at y_full=0.20
				// vs ~1.16 at raw y_lim=0.234, both energies sit cleanly inside (grainLo=2, grainHi=8) with ~0.10 g delta!).
				std::vector<float> p10gLimData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
				{
					p10gLimData[i * 4u + 0u] = 25.0f;
					p10gLimData[i * 4u + 3u] = 1.0f;
				}
				pl_tex_params lgp{};
				lgp.w = bw; lgp.h = bh; lgp.format = rgba32f; lgp.sampleable = true; lgp.initial_data = p10gLimData.data();
				TexGuard p10gLimTex(gpu, pl_tex_create(gpu, &lgp));
				Assert::IsNotNull(p10gLimTex.tex);

				Route4k::Terms terms;
				terms.p10gTex = p10gLimTex.tex;
				terms.grainLo = 2.0f;
				terms.grainHi = 8.0f;
				terms.grainFloor = 0.4f;
				terms.p10gCodeToEightBit = 255.0f / 1023.0f;
				terms.p10gBlockPx = 16;

				Route4k::Module modLim;
				Route4kGuard guardLim(gpu, modLim);
				pl_frame outLim{};
				Assert::IsTrue(modLim.Apply(gpu, dev.dispatch, srcLim, plan, cfg, outLim, 0, terms));
				std::vector<float> gotLim;
				Assert::IsTrue(DownloadFloats(gpu, outLim.planes[0].texture, gotLim));

				const VpMeasure::GuardTransferParams gt = VpMeasure::GuardTransfer(srcLim.color);
				const float p10gScale = AdaptiveDownscale::kEdgeEnergyPerSigma * terms.p10gCodeToEightBit;
				float maxUnrangedErr = 0.0f, maxRawBugDiff = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						const double yFull = (std::max)(0.0, (std::min)(1.0, (static_cast<double>(fLimPx[i]) - 64.0 / 1023.0) * (1023.0 / 876.0)));
						const float slopeOk = HybridBlend::GrainDomainSlope(2.0f, gt.mode, gt.a, gt.b, gt.g, yFull);
						const float slopeRawBug = HybridBlend::GrainDomainSlope(2.0f, gt.mode, gt.a, gt.b, gt.g, static_cast<double>(fLimPx[i]));
						const float gOk = HybridBlend::GrainBlockTerm(25.0f, 2.0f, 8.0f, 0.4f, p10gScale * slopeOk);
						const float gRawBug = HybridBlend::GrainBlockTerm(25.0f, 2.0f, 8.0f, 0.4f, p10gScale * slopeRawBug);
						const float want = HybridBlend::BlendLuma(sLimPx[i], fLimPx[i], gOk);
						const float rawBug = HybridBlend::BlendLuma(sLimPx[i], fLimPx[i], gRawBug);
						maxUnrangedErr = (std::max)(maxUnrangedErr, std::fabs(gotLim[i] - want));
						maxRawBugDiff = (std::max)(maxRawBugDiff, std::fabs(gotLim[i] - rawBug));
					}
				Assert::IsTrue(maxUnrangedErr <= 2e-4f,
					(L"HIGH #4: limited-range Y must un-range [64/1023, 940/1023] -> [0,1] before hb_grain_slope, err=" +
						std::to_wstring(maxUnrangedErr)).c_str());
				Assert::IsTrue(maxRawBugDiff > 3e-4f,
					(L"HIGH #4 negative control: un-ranged PQ slope must diverge from raw limited-range Y bug, diff=" +
						std::to_wstring(maxRawBugDiff)).c_str());
			}

			// HIGH #4 negative control 5: cropped source.crop MUST prevent bar-region edge/P10g/motion maps
			// outside active crop [0, 16..48] from contaminating active-crop pixels near the crop border!
			{
				// Bar rows (y < 16 or y >= 48) have extreme edge (1023) and heavy grain (N_b = 10000);
				// active crop rows (16 <= y < 48) have zero edge and zero grain.
				std::vector<float> edgeBar(static_cast<size_t>(sw) * sh, 0.0f);
				std::vector<float> edgeClean(static_cast<size_t>(sw) * sh, 0.0f);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
						edgeBar[static_cast<size_t>(y) * sw + x] = (y < 16 || y >= 48) ? 1023.0f : 0.0f;
				pl_tex_params etp{};
				etp.w = sw; etp.h = sh; etp.format = r32f; etp.sampleable = true; etp.initial_data = edgeBar.data();
				TexGuard edgeBarTex(gpu, pl_tex_create(gpu, &etp));
				etp.initial_data = edgeClean.data();
				TexGuard edgeCleanTex(gpu, pl_tex_create(gpu, &etp));

				std::vector<float> p10gBar(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				std::vector<float> p10gClean(static_cast<size_t>(bw) * bh * 4u, 0.0f);
				for (int by = 0; by < bh; ++by)
					for (int bx = 0; bx < bw; ++bx)
						if (by == 0 || by == bh - 1)
							p10gBar[(static_cast<size_t>(by) * bw + bx) * 4u] = 10000.0f;
				pl_tex_params ptp{};
				ptp.w = bw; ptp.h = bh; ptp.format = rgba32f; ptp.sampleable = true; ptp.initial_data = p10gBar.data();
				TexGuard p10gBarTex(gpu, pl_tex_create(gpu, &ptp));
				ptp.initial_data = p10gClean.data();
				TexGuard p10gCleanTex(gpu, pl_tex_create(gpu, &ptp));
				Assert::IsTrue(edgeBarTex.tex && edgeCleanTex.tex && p10gBarTex.tex && p10gCleanTex.tex);

				auto runCropped = [&](pl_tex eTex, pl_tex gTex, pl_rect2df cropRect) -> std::vector<float> {
					pl_frame srcC{};
					srcC.num_planes = 1;
					srcC.planes[0].texture = yTex.tex;
					srcC.planes[0].components = 1;
					srcC.planes[0].component_mapping[0] = PL_CHANNEL_Y;
					srcC.repr.sys = PL_COLOR_SYSTEM_BT_709;
					srcC.repr.levels = PL_COLOR_LEVELS_FULL;
					srcC.color.primaries = PL_COLOR_PRIM_BT_709;
					srcC.color.transfer = PL_COLOR_TRC_GAMMA22;
					srcC.crop = cropRect;

					Route4k::Terms t;
					t.edgeTex = eTex;
					t.p10gTex = gTex;
					t.grainLo = 2.0f;
					t.grainHi = 8.0f;
					t.grainFloor = 0.0f;
					t.p10gCodeToEightBit = 255.0f / 1023.0f;
					t.p10gBlockPx = 16;

					Route4k::Module modC;
					Route4kGuard guardC(gpu, modC);
					pl_frame outC{};
					Assert::IsTrue(modC.Apply(gpu, dev.dispatch, srcC, plan, cfg, outC, 0, t));
					std::vector<float> px;
					Assert::IsTrue(DownloadFloats(gpu, outC.planes[0].texture, px));
					return px;
				};

				const pl_rect2df activeCrop{ 0.0f, 16.0f, static_cast<float>(sw), 48.0f };
				const pl_rect2df fullCrop{ 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				const std::vector<float> withBarCropped = runCropped(edgeBarTex.tex, p10gBarTex.tex, activeCrop);
				const std::vector<float> cleanCropped = runCropped(edgeCleanTex.tex, p10gCleanTex.tex, activeCrop);
				// Negative control: same bar maps WITHOUT active crop (fullCrop) DO bleed into rows y in [32, 48)!
				const std::vector<float> uncroppedBleed = runCropped(edgeCleanTex.tex, p10gBarTex.tex, fullCrop);
				const std::vector<float> uncroppedClean = runCropped(edgeCleanTex.tex, p10gCleanTex.tex, fullCrop);

				float maxActiveBarContam = 0.0f, maxUncroppedBleedDiff = 0.0f;
				for (int y = 32; y < 96; ++y)   // active crop in 2x dst [32, 96)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						maxActiveBarContam = (std::max)(maxActiveBarContam, std::fabs(withBarCropped[i] - cleanCropped[i]));
						if (y < 48)   // top 8 src rows inside active crop where uncropped bilinear hits block by=0!
							maxUncroppedBleedDiff = (std::max)(maxUncroppedBleedDiff, std::fabs(uncroppedBleed[i] - uncroppedClean[i]));
					}
				Assert::IsTrue(maxActiveBarContam <= 1e-6f,
					(L"HIGH #4: cropped source.crop must prevent bar edge/P10g contamination inside active crop, err=" +
						std::to_wstring(maxActiveBarContam)).c_str());
				Assert::IsTrue(maxUncroppedBleedDiff > 1e-3f,
					(L"HIGH #4 negative control: without active crop, bar P10g block must bleed into rows [32,48), diff=" +
						std::to_wstring(maxUncroppedBleedDiff)).c_str());
			}
		}

		// CRITICAL #2 (WARP GPU): on a 2x rebased frame (srcW x srcH = 64x64, deliveredW x deliveredH = 128x128),
		// kP10gGrainLevel is computed on the delivered raster (8x8 blocks of 16px). Route4k MUST map output UV
		// with deliveredW x deliveredH so bottom-right output samples bottom-right p10g_tex (with live GPU negative
		// control proving the old {srcW, srcH} mapping reads top-left quadrant in bottom-right output!).
		BEGIN_TEST_METHOD_ATTRIBUTE(RebasedP10gSamplesDeliveredQuadrantsNotTopLeft)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebasedP10gSamplesDeliveredQuadrantsNotTopLeft)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64;
			const int delivW = sw * 2, delivH = sh * 2;
			const int dw = delivW, dh = delivH;
			const int blkPx = 16;
			const int bw = delivW / blkPx, bh = delivH / blkPx;   // 8 x 8 delivered-raster P10g blocks
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r32f && rgba32f);

			std::vector<float> yIn(static_cast<size_t>(sw) * sh, 0.5f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yIn[static_cast<size_t>(y) * sw + x] = (((x / 2) + (y / 2)) & 1) ? 0.75f : 0.25f;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = r32f; tp.sampleable = true; tp.initial_data = yIn.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(yTex.tex);

			// Distinct quadrant grain levels in the 8x8 delivered P10g map:
			//   top-left (bx < 4, by < 4):     N_b = 0.0   -> g = 1.0 (sharp)
			//   bottom-right (bx >= 4, by >= 4): N_b = 400.0 -> g = 0.0 (safe)
			//   top-right (bx >= 4, by < 4):   N_b = 400.0 -> g = 0.0 (safe)
			//   bottom-left (bx < 4, by >= 4): N_b = 0.0   -> g = 1.0 (sharp)
			std::vector<float> p10gData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (int by = 0; by < bh; ++by)
				for (int bx = 0; bx < bw; ++bx)
				{
					const size_t idx = (static_cast<size_t>(by) * bw + bx) * 4u;
					p10gData[idx + 0u] = (bx >= bw / 2) ? 400.0f : 0.0f;
					p10gData[idx + 3u] = 1.0f;
				}
			pl_tex_params gp{};
			gp.w = bw; gp.h = bh; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = p10gData.data();
			TexGuard p10gTex(gpu, pl_tex_create(gpu, &gp));
			Assert::IsNotNull(p10gTex.tex);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::RebasedOnly;
			cfg.wBase = 1.0f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.0f;
			cfg.safeAntiring = 0.0f;
			cfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, delivW, delivH, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			ScalerPass::Module sharpRef, safeRef;
			ScalerGuard sg1(gpu, sharpRef), sg2(gpu, safeRef);
			const ScalerPass::Source spSrc = { yTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			ScalerPass::Settings st;
			st.filter = cfg.sharpFilter; st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
			st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.0f;
			pl_tex sharpTex = nullptr, safeTex = nullptr;
			Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, sharpTex, 0));
			st.filter = cfg.safeFilter;
			Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, safeTex, 0));
			std::vector<float> sharpPx, safePx;
			Assert::IsTrue(DownloadFloats(gpu, sharpTex, sharpPx));
			Assert::IsTrue(DownloadFloats(gpu, safeTex, safePx));

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = yTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_FULL;
			src.color.primaries = PL_COLOR_PRIM_BT_709;
			src.color.transfer = PL_COLOR_TRC_GAMMA22;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			auto runWithDelivered = [&](int tw, int th) -> std::vector<float> {
				Route4k::Terms terms;
				terms.p10gTex = p10gTex.tex;
				terms.grainLo = 2.0f;
				terms.grainHi = 8.0f;
				terms.grainFloor = 0.0f;
				terms.p10gCodeToEightBit = 255.0f / 1023.0f;
				terms.p10gBlockPx = blkPx;
				terms.deliveredW = tw;
				terms.deliveredH = th;
				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, terms));
				std::vector<float> px;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
				return px;
			};

			// Fixed mapping: deliveredW = 2*srcW, deliveredH = 2*srcH.
			const std::vector<float> fixedPx = runWithDelivered(delivW, delivH);
			// Negative control reproducing old pre-fix {srcW, srcH} mapping (deliveredW/H omitted -> falls back to srcW/srcH).
			const std::vector<float> oldSrcSizePx = runWithDelivered(0, 0);

			float maxTlErrSharp = 0.0f, maxBrErrSafe = 0.0f, maxBrDiffSharp = 0.0f;
			float maxOldBrErrSharp = 0.0f, maxOldBrDiffFixed = 0.0f;
			for (int y = 8; y < 48; ++y)
				for (int x = 8; x < 48; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					maxTlErrSharp = (std::max)(maxTlErrSharp, std::fabs(fixedPx[i] - sharpPx[i]));
				}
			for (int y = 80; y < 120; ++y)
				for (int x = 80; x < 120; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					maxBrErrSafe = (std::max)(maxBrErrSafe, std::fabs(fixedPx[i] - safePx[i]));
					maxBrDiffSharp = (std::max)(maxBrDiffSharp, std::fabs(fixedPx[i] - sharpPx[i]));
					maxOldBrErrSharp = (std::max)(maxOldBrErrSharp, std::fabs(oldSrcSizePx[i] - sharpPx[i]));
					maxOldBrDiffFixed = (std::max)(maxOldBrDiffFixed, std::fabs(oldSrcSizePx[i] - fixedPx[i]));
				}
			Assert::IsTrue(maxTlErrSharp <= 2e-4f,
				(L"CRITICAL #2: top-left rebased quadrant must sample top-left p10g (sharp), err=" + std::to_wstring(maxTlErrSharp)).c_str());
			Assert::IsTrue(maxBrErrSafe <= 2e-4f,
				(L"CRITICAL #2: bottom-right rebased quadrant must sample bottom-right p10g (safe), err=" + std::to_wstring(maxBrErrSafe)).c_str());
			Assert::IsTrue(maxBrDiffSharp > 2e-3f,
				(L"CRITICAL #2: bottom-right output must diverge from sharp branch, diff=" + std::to_wstring(maxBrDiffSharp)).c_str());
			Assert::IsTrue(maxOldBrErrSharp <= 2e-4f && maxOldBrDiffFixed > 2e-3f,
				(L"CRITICAL #2 negative control: old {srcW, srcH} mapping reads top-left (sharp) in bottom-right quadrant, oldErrSharp=" +
					std::to_wstring(maxOldBrErrSharp) + L" diffFixed=" + std::to_wstring(maxOldBrDiffFixed)).c_str());
		}

		// LOW #12 (WARP GPU): LSB-aligned 10-bit r16 UNORM (color_depth=10, sample_depth=16, bit_shift=0)
		// limited-range PQ luma MUST un-range via VpvGpu::CodeUnit (64/65535..940/65535 -> [0, 1]) before
		// hb_grain_slope(y_ref), instead of assuming MSB-aligned 64/1023 which clamps LSB values to 0.0!
		BEGIN_TEST_METHOD_ATTRIBUTE(LsbAlignedTenBitR16LimitedYUnrangesViaCodeUnit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LsbAlignedTenBitR16LimitedYUnrangesViaCodeUnit)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			const int bw = sw / 16, bh = sh / 16;
			pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r16 && rgba32f);

			// LSB-aligned 10-bit limited codes around y_full = 0.58 (PQ slope ~3.1 vs slope(0.0) ~ 0.0):
			// y_full=0.48 -> code 484, y_full=0.68 -> code 660 (stored in low 10 bits of uint16_t, bit_shift=0).
			const uint16_t codeLo = 484u;
			const uint16_t codeHi = 660u;
			std::vector<uint16_t> yIn(static_cast<size_t>(sw) * sh, codeLo);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yIn[static_cast<size_t>(y) * sw + x] = (((x / 2) + (y / 2)) & 1) ? codeHi : codeLo;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = r16; tp.sampleable = true; tp.initial_data = yIn.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(yTex.tex);

			std::vector<float> p10gData(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				p10gData[i * 4u + 0u] = 16.0f;   // sigma_10=4 -> unscaled 8-bit energy 3.56; with PQ slope ~3.1 -> ~11.0 (safe)
				p10gData[i * 4u + 3u] = 1.0f;
			}
			pl_tex_params gp{};
			gp.w = bw; gp.h = bh; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = p10gData.data();
			TexGuard p10gTex(gpu, pl_tex_create(gpu, &gp));
			Assert::IsNotNull(p10gTex.tex);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 1.0f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.0f;
			cfg.safeAntiring = 0.0f;
			cfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			ScalerPass::Module sharpRef, safeRef;
			ScalerGuard sg1(gpu, sharpRef), sg2(gpu, safeRef);
			const ScalerPass::Source spSrc = { yTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			ScalerPass::Settings st;
			st.filter = cfg.sharpFilter; st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
			st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.0f;
			pl_tex sharpTex = nullptr, safeTex = nullptr;
			Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, sharpTex, 0));
			st.filter = cfg.safeFilter;
			Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, safeTex, 0));
			std::vector<float> sharpPx, safePx;
			Assert::IsTrue(DownloadFloats(gpu, sharpTex, sharpPx));
			Assert::IsTrue(DownloadFloats(gpu, safeTex, safePx));

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = yTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.repr.bits.color_depth = 10;
			src.repr.bits.sample_depth = 16;
			src.repr.bits.bit_shift = 0;   // LSB-aligned 10-bit in r16 UNORM
			src.color.primaries = PL_COLOR_PRIM_BT_2020;
			src.color.transfer = PL_COLOR_TRC_PQ;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			Assert::AreEqual(1.0 / 65535.0, VpvGpu::CodeUnit(yTex.tex, src.repr.bits, 10), 1e-12,
				L"LOW #12: LSB-aligned 10-bit r16 CodeUnit must be 1/65535");

			Route4k::Terms terms;
			terms.p10gTex = p10gTex.tex;
			terms.grainLo = 2.0f;
			terms.grainHi = 8.0f;
			terms.grainFloor = 0.0f;
			terms.p10gCodeToEightBit = 255.0f / 1023.0f;
			terms.p10gBlockPx = 16;

			Route4k::Module mod;
			Route4kGuard guard(gpu, mod);
			pl_frame out{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, terms));
			std::vector<float> gotPx;
			Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, gotPx));

			const VpMeasure::GuardTransferParams gt = VpMeasure::GuardTransfer(src.color);
			const float p10gScale = AdaptiveDownscale::kEdgeEnergyPerSigma * terms.p10gCodeToEightBit;
			float maxParityErr = 0.0f, maxOldMsbBugDiff = 0.0f;
			for (int y = 8; y < dh - 8; ++y)
				for (int x = 8; x < dw - 8; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					const double yFullCodeUnit = (std::max)(0.0, (std::min)(1.0,
						(static_cast<double>(safePx[i]) - 64.0 / 65535.0) * (65535.0 / 876.0)));
					const double yFullOldMsbBug = (std::max)(0.0, (std::min)(1.0,
						(static_cast<double>(safePx[i]) - 64.0 / 1023.0) * (1023.0 / 876.0)));
					const float slopeOk = HybridBlend::GrainDomainSlope(2.0f, gt.mode, gt.a, gt.b, gt.g, yFullCodeUnit);
					const float slopeBug = HybridBlend::GrainDomainSlope(2.0f, gt.mode, gt.a, gt.b, gt.g, yFullOldMsbBug);
					const float gOk = HybridBlend::GrainBlockTerm(16.0f, 2.0f, 8.0f, 0.0f, p10gScale * slopeOk);
					const float gBug = HybridBlend::GrainBlockTerm(16.0f, 2.0f, 8.0f, 0.0f, p10gScale * slopeBug);
					const float want = HybridBlend::BlendLuma(sharpPx[i], safePx[i], gOk);
					const float oldBug = HybridBlend::BlendLuma(sharpPx[i], safePx[i], gBug);
					maxParityErr = (std::max)(maxParityErr, std::fabs(gotPx[i] - want));
					maxOldMsbBugDiff = (std::max)(maxOldMsbBugDiff, std::fabs(gotPx[i] - oldBug));
				}
			Assert::IsTrue(maxParityErr <= 1e-5f,
				(L"LOW #12: LSB-aligned 10-bit r16 must match CodeUnit un-ranging, err=" + std::to_wstring(maxParityErr)).c_str());
			Assert::IsTrue(maxOldMsbBugDiff > 1e-4f,
				(L"LOW #12 negative control: CodeUnit un-ranging must diverge from broken MSB-assumed 64/1023 formula, diff=" +
					std::to_wstring(maxOldMsbBugDiff)).c_str());
		}

		// HIGH #3 (WARP GPU): verifies EntranceSegment::Segment::Route4k:
		//   (a) motionStrength == 0.0f gates kP3AnalysisField acquire (0 wasted P3 acquires);
		//   (b) live AdaptiveDownscale::Settings (motionStrength > 0, grainFloor, speedLo/Hi) + frameSeconds
		//       thread through PlanRoute4k -> Terms and drive UpdateMotion visibly on the GPU;
		//   (c) ProcessedB Path::Extra fallback passes nextSequence (frame B), NOT aSequence (frame A), into
		//       Route4k::Terms so frame B's pixels receive frame B's P10g/edge/field terms!
		BEGIN_TEST_METHOD_ATTRIBUTE(EntranceSegmentThreadsMotionSettingsGatesP3AndUsesNextSeqOnPathExtra)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EntranceSegmentThreadsMotionSettingsGatesP3AndUsesNextSeqOnPathExtra)
		{
			struct LiveMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* targetHost = nullptr;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				const char* Name() const override { return "test.route4k_entrance_memo"; }
				void* Query(const char* id) override
				{
					return (id && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == targetHost && memo)
					{
						fm.memo = memo;
						fm.host = h;
						fm.seq = seq;
					}
					return fm;
				}
			};

			struct WarpSegHost final : public EntranceSegment::Host
			{
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				bool fieldAheadReady = false;
				int fieldAheadCalls = 0;
				std::string engagedFallback;
				WarpSegHost(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d) {}
				pl_gpu Gpu() const override { return gpu; }
				pl_dispatch Dispatch() override { return dispatch; }
				void EngageFallback(const std::string& id, const std::string& reason) override
				{
					if (id == "4K route") engagedFallback = reason;
				}
				void ReleaseFallback(const std::string& id) override
				{
					if (id == "4K route") engagedFallback.clear();
				}
				bool FieldAhead(uint64_t, uint64_t, std::string& why) override
				{
					++fieldAheadCalls;
					if (fieldAheadReady)
						return true;
					why = "test fallback to Path::Extra";
					return false;
				}
				Field FieldOf(uint64_t) const override { return Field(); }
				NextUpload Next() const override { return NextUpload(); }
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			const int bw = sw / 16, bh = sh / 16;
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_RENDERABLE));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r32f && rgba32f);

			std::vector<float> yIn(static_cast<size_t>(sw) * sh, 0.5f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yIn[static_cast<size_t>(y) * sw + x] = (((x / 2) + (y / 2)) & 1) ? 0.75f : 0.25f;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = r32f; tp.sampleable = true; tp.renderable = true; tp.initial_data = yIn.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &tp));

			std::vector<float> p10gHeavy(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			std::vector<float> p10gZero(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				p10gHeavy[i * 4u + 0u] = 400.0f;
				p10gHeavy[i * 4u + 3u] = 1.0f;
				p10gZero[i * 4u + 3u] = 1.0f;
			}
			pl_tex_params gp{};
			gp.w = bw; gp.h = bh; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = p10gHeavy.data();
			TexGuard p10gHeavyTex(gpu, pl_tex_create(gpu, &gp));
			gp.initial_data = p10gZero.data();
			TexGuard p10gZeroTex(gpu, pl_tex_create(gpu, &gp));

			std::vector<float> fieldFast(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (int by = 0; by < bh; ++by)
				for (int bx = 0; bx < bw; ++bx)
				{
					const size_t idx = (static_cast<size_t>(by) * bw + bx) * 4u;
					fieldFast[idx + 0u] = (bx < bw / 2) ? 0.0f : 12.0f;
					fieldFast[idx + 2u] = 1.0f;
				}
			pl_tex_params fp{};
			fp.w = bw; fp.h = bh; fp.format = rgba32f; fp.sampleable = true; fp.initial_data = fieldFast.data();
			TexGuard fastFieldTex(gpu, pl_tex_create(gpu, &fp));
			float trustVal = 1.0f;
			pl_tex_params trp{};
			trp.w = 1; trp.h = 1; trp.format = r32f; trp.sampleable = true; trp.initial_data = &trustVal;
			TexGuard trustTex(gpu, pl_tex_create(gpu, &trp));
			Assert::IsTrue(yTex.tex && p10gHeavyTex.tex && p10gZeroTex.tex && fastFieldTex.tex && trustTex.tex);

			// Independent sharp and safe references for exact parity checks.
			ScalerPass::Module sharpRef, safeRef;
			ScalerGuard sg1(gpu, sharpRef), sg2(gpu, safeRef);
			const ScalerPass::Source spSrc = { yTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			ScalerPass::Settings st;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", st.filter));
			st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
			st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.0f;
			pl_tex sharpTex = nullptr, safeTex = nullptr;
			Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, sharpTex, 0));
			Assert::IsTrue(Route4k::ParseKernel("hermite", st.filter));
			st.antiring = 0.5f;
			Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, safeTex, 0));
			std::vector<float> sharpPx, safePx;
			Assert::IsTrue(DownloadFloats(gpu, sharpTex, sharpPx));
			Assert::IsTrue(DownloadFloats(gpu, safeTex, safePx));

			int hostTag = 0;
			int p3AcquireCount = 0;
			std::vector<uint64_t> p10gAcquiredSeqs;
			auto memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(false);
			memo->SetGpuBudget(false, 0);

			VpSkeleton::OwnerFill p10gFill;
			p10gFill.variantAxes = 0;
			p10gFill.view = true;
			p10gFill.frameScoped = true;
			p10gFill.renderThreadOnly = true;
			p10gFill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				p10gAcquiredSeqs.push_back(req.seq);
				// Even seqs (20) carry heavy grain (safe); odd seqs (21) and seq 12 carry zero grain (sharp).
				pl_tex chosen = (req.seq == 20u) ? p10gHeavyTex.tex : p10gZeroTex.tex;
				auto facts = std::make_shared<GrainSplit::LevelGpu::P10gFacts>();
				facts->sourceBits = 10;
				facts->blockPx = 16;
				facts->codeToEightBit = 255.0 / 1023.0;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(chosen));
				out.gpu.textureSet = GrainSplit::LevelGpu::P10gFactsTag();
				out.gpu.width = static_cast<uint32_t>(bw);
				out.gpu.height = static_cast<uint32_t>(bh);
				out.gpu.bytes = 0;
				out.gpu.keepAlive = facts;
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
				return true;
			};
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP10gGrainLevel, VpSkeleton::AcquireForm::Gpu,
				"repair/grain_split", std::move(p10gFill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			VpSkeleton::OwnerFill p3Fill;
			p3Fill.variantAxes = 0;
			p3Fill.view = true;
			p3Fill.frameScoped = true;
			p3Fill.renderThreadOnly = true;
			p3Fill.fill = [&](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				++p3AcquireCount;
				auto vf = std::make_shared<VpMotion::VerifiedField>();
				vf->fwd = fastFieldTex.tex;
				vf->trust = trustTex.tex;
				vf->gridW = bw;
				vf->gridH = bh;
				vf->blockSize = 16;
				vf->scaleToSourcePx = 1.0f;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(vf->fwd));
				out.gpu.textureSet = VpMotion::P3FieldFactsTag();
				out.gpu.width = static_cast<uint32_t>(bw);
				out.gpu.height = static_cast<uint32_t>(bh);
				out.gpu.bytes = 0;
				out.gpu.keepAlive = vf;
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
				return true;
			};
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP3AnalysisField, VpSkeleton::AcquireForm::Gpu,
				"motion/estimation", std::move(p3Fill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			auto* hubMod = new LiveMemoDemand();
			hubMod->targetHost = &hostTag;
			hubMod->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(hubMod));
			struct HubScopeGuard
			{
				const void* host;
				explicit HubScopeGuard(const void* h) : host(h) {}
				~HubScopeGuard()
				{
					Vpv::Hub::ForgetCurrentFrame(host);
					Vpv::Hub::ResetThisThreadFrameForTesting();
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			} hubGuard(&hostTag);

			WarpSegHost segHost(gpu, dev.dispatch);
			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::ScalingRoute4k, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingRoute4k, true);
			bool entranceOnce = true;
			double rebaseF = 1.0, rebaseFX = 1.0, fromF = 1.0, fromFX = 1.0, debandThr = 0.0;
			VpDebander::Params debandP{};
			DetailPulse::Params pulseP{};
			TextureRestore::Params restoreP{};
			bool pulseRuns = false, restoreRuns = false;
			std::string pulseInact, restoreInact;
			uint64_t pulseAhead = 0;
			EntranceSegment::Bindings bind{};
			bind.slots = &slots;
			bind.entranceOnceSetting = &entranceOnce;
			bind.rebaseFactor = &rebaseF;
			bind.rebaseFactorX = &rebaseFX;
			bind.rebaseFromFactor = &fromF;
			bind.rebaseFromFactorX = &fromFX;
			bind.debandThreshold = &debandThr;
			bind.vpDebandParams = &debandP;
			bind.detailPulseParams = &pulseP;
			bind.textureRestoreParams = &restoreP;
			bind.detailPulseRuns = &pulseRuns;
			bind.textureRestoreRuns = &restoreRuns;
			bind.detailPulseInactive = &pulseInact;
			bind.textureRestoreInactive = &restoreInact;
			bind.detailPulseAheadSequence = &pulseAhead;

			EntranceSegment::Segment seg(segHost, bind);
			struct SegReleaseGuard
			{
				EntranceSegment::Segment& s;
				pl_gpu g;
				~SegReleaseGuard() { s.ReleaseDevice(g); }
			} segGuard{ seg, gpu };

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = yTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_FULL;
			src.color.primaries = PL_COLOR_PRIM_BT_709;
			src.color.transfer = PL_COLOR_TRC_GAMMA22;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			const pl_rect2df targetCrop{ 0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh) };

			RendererExtension::FrameContext fc{};
			fc.host = &hostTag;
			fc.phase = RendererExtension::FramePhase::Entrance;
			fc.seq = 12;
			fc.nextSeq = 13;
			Vpv::Hub::RecordCurrentFrame(fc);

			// (a) motionStrength == 0.0f MUST gate kP3AnalysisField acquire (zero wasted P3 acquire).
			AdaptiveDownscale::Settings adOff;
			adOff.grainFloor = 0.0f;
			adOff.motionStrength = 0.0f;
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &adOff, 1.0f / 24.0f);
			EntranceSegment::Request req12{};
			req12.path = EntranceSegment::Path::Main;
			req12.sequence = 12u;
			req12.source = &src;
			req12.image = &src;
			pl_frame outNoMotion = src;
			Assert::IsTrue(seg.Run(req12, outNoMotion));
			Assert::AreEqual(0, p3AcquireCount,
				L"HIGH #3: motionStrength == 0.0f must gate kP3AnalysisField acquire (0 wasted acquires)");
			std::vector<float> noMotionPx;
			Assert::IsTrue(DownloadFloats(gpu, outNoMotion.planes[0].texture, noMotionPx));

			// (b) motionStrength == 1.0f threads active settings & frameSeconds, acquires P3, and pulls fast right half toward safe!
			AdaptiveDownscale::Settings adOn = adOff;
			adOn.motionStrength = 1.0f;
			adOn.motionFloor = 0.0f;
			adOn.motionSpeedLo = 0.05f;
			adOn.motionSpeedHi = 0.10f;
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &adOn, 1.0f / 24.0f);
			pl_frame outWithMotion = src;
			Assert::IsTrue(seg.Run(req12, outWithMotion));
			Assert::IsTrue(p3AcquireCount >= 1,
				L"HIGH #3: motionStrength > 0.0f must acquire kP3AnalysisField and run UpdateMotion");
			std::vector<float> withMotionPx;
			Assert::IsTrue(DownloadFloats(gpu, outWithMotion.planes[0].texture, withMotionPx));
			float maxMotionRightDiff = 0.0f;
			for (int y = 8; y < dh - 8; ++y)
				for (int x = dw / 2 + 8; x < dw - 8; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					maxMotionRightDiff = (std::max)(maxMotionRightDiff, std::fabs(withMotionPx[i] - noMotionPx[i]));
				}
			Assert::IsTrue(maxMotionRightDiff > 2e-3f,
				(L"HIGH #3: live motionStrength must visibly pull fast-moving right half toward safe, diff=" +
					std::to_wstring(maxMotionRightDiff)).c_str());

			// (c) ProcessedB Path::Extra fallback MUST pass nextSequence (21, zero grain -> w = wBase = 1.0 sharp
			//     after NEW-03) rather than aSequence (20, heavy grain -> w = 0.0 safe) into Route4k::Terms, and
			//     PlanRoute4k must honor caller-provided wBase (adaptiveUpscaleWBase * BitrateScale) rather than 0.5!
			fc.seq = 20;
			fc.nextSeq = 21;
			Vpv::Hub::RecordCurrentFrame(fc);
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &adOff, 1.0f / 24.0f, 1.0);
			const EntranceSegment::OwnedEntrance* ownedA = seg.ProcessedA(src, 20u, 21u, &src);
			Assert::IsNotNull(ownedA);
			p10gAcquiredSeqs.clear();
			const EntranceSegment::OwnedEntrance* ownedB = seg.ProcessedB(src, 21u, 20u);
			Assert::IsNotNull(ownedB);
			Assert::IsTrue(std::find(p10gAcquiredSeqs.begin(), p10gAcquiredSeqs.end(), 21u) != p10gAcquiredSeqs.end(),
				L"HIGH #3: ProcessedB Path::Extra must acquire kP10gGrainLevel for nextSequence (21)");
			Assert::IsTrue(std::find(p10gAcquiredSeqs.begin(), p10gAcquiredSeqs.end(), 20u) == p10gAcquiredSeqs.end(),
				L"HIGH #3: ProcessedB Path::Extra must NOT acquire kP10gGrainLevel for aSequence (20)");

			std::vector<float> pxA, pxB;
			Assert::IsTrue(DownloadFloats(gpu, ownedA->frame.planes[0].texture, pxA));
			Assert::IsTrue(DownloadFloats(gpu, ownedB->frame.planes[0].texture, pxB));
			float maxAErrSafe = 0.0f, maxBErrSharp = 0.0f, maxBDiffOldHalf = 0.0f, maxABDiff = 0.0f;
			for (int y = 8; y < dh - 8; ++y)
				for (int x = 8; x < dw - 8; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					const float oldHalf = HybridBlend::BlendLuma(sharpPx[i], safePx[i], 0.5f);
					maxAErrSafe = (std::max)(maxAErrSafe, std::fabs(pxA[i] - safePx[i]));
					maxBErrSharp = (std::max)(maxBErrSharp, std::fabs(pxB[i] - sharpPx[i]));
					maxBDiffOldHalf = (std::max)(maxBDiffOldHalf, std::fabs(pxB[i] - oldHalf));
					maxABDiff = (std::max)(maxABDiff, std::fabs(pxB[i] - pxA[i]));
				}
			Assert::IsTrue(maxAErrSafe <= 2e-4f,
				(L"HIGH #3: ProcessedA(seq=20, heavy grain) must match safe branch, err=" + std::to_wstring(maxAErrSafe)).c_str());
			Assert::IsTrue(maxBErrSharp <= 2e-4f && maxBDiffOldHalf > 2e-3f,
				(L"NEW-03: ProcessedB Path::Extra(nextSeq=21, zero grain, wBase=1.0) must reach full sharp (not capped at 0.5), errSharp=" +
					std::to_wstring(maxBErrSharp) + L" diffOldHalf=" + std::to_wstring(maxBDiffOldHalf)).c_str());
			Assert::IsTrue(maxABDiff > 2e-3f,
				(L"HIGH #3 negative control: frame B Path::Extra output must diverge from frame A (not inherit aSequence terms), diff=" +
					std::to_wstring(maxABDiff)).c_str());

			// NEW-03 bitrate-scaled wBase verification: threading wBase = 0.8 * BitrateScale(0.4, 0.4) scales blend weight accurately.
			{
				const double bitrateW = 0.8 * AdaptiveDownscale::BitrateScale(0.4, 0.4);
				seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &adOff, 1.0f / 24.0f, bitrateW);
				fc.seq = 22;
				fc.nextSeq = 23;
				Vpv::Hub::RecordCurrentFrame(fc);
				EntranceSegment::Request req22{};
				req22.path = EntranceSegment::Path::Main;
				req22.sequence = 22u;
				req22.source = &src;
				req22.image = &src;
				pl_frame outScaled = src;
				Assert::IsTrue(seg.Run(req22, outScaled));
				std::vector<float> scaledPx;
				Assert::IsTrue(DownloadFloats(gpu, outScaled.planes[0].texture, scaledPx));
				float maxScaledErr = 0.0f, maxDiffHalf = 0.0f, maxDiffSharp = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						const float want = HybridBlend::BlendLuma(sharpPx[i], safePx[i], static_cast<float>(bitrateW));
						const float oldHalf = HybridBlend::BlendLuma(sharpPx[i], safePx[i], 0.5f);
						maxScaledErr = (std::max)(maxScaledErr, std::fabs(scaledPx[i] - want));
						maxDiffHalf = (std::max)(maxDiffHalf, std::fabs(scaledPx[i] - oldHalf));
						maxDiffSharp = (std::max)(maxDiffSharp, std::fabs(scaledPx[i] - sharpPx[i]));
					}
				Assert::IsTrue(maxScaledErr <= 2e-4f && maxDiffHalf > 1e-3f && maxDiffSharp > 2e-3f,
					(L"NEW-03: PlanRoute4k bitrate-scaled wBase must match HybridBlend(wBase) and diverge from hardcoded 0.5 and 1.0, err=" +
						std::to_wstring(maxScaledErr) + L" diffHalf=" + std::to_wstring(maxDiffHalf)).c_str());
			}

			// (d) HIGH-1 + NEW-02: with motionStrength == 1.0f, ScalingRoute4k is STATEFUL (StatelessNow() == false):
			//     (d1) when FieldAhead returns false, ProcessedB falls back to Path::Extra (Role::B, NOT Role::A),
			//          gates kP3AnalysisField acquire OFF (0 acquires), conservatively leans to motionFloor = 0.0 (safePx
			//          everywhere, per HybridBlend.h:17 / N1.4) while visibly surfacing the degraded-live-maps fallback,
			//          and does NOT poison frame 31's subsequent ProcessedA (which acquires P3 and renders sharp on the
			//          stationary left half x < dw/2 and safe on the fast right half x >= dw/2);
			//     (d2) when FieldAhead returns true, ProcessedB runs ProcessBAsA (Path::Main on seq 41), acquires P3,
			//          caches motion-adapted B as Role::A, and frame 41's subsequent ProcessedA reuses that exact entry!
			fc.seq = 30;
			fc.nextSeq = 31;
			Vpv::Hub::RecordCurrentFrame(fc);
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &adOn, 1.0f / 24.0f, 1.0);
			segHost.fieldAheadReady = false;
			segHost.fieldAheadCalls = 0;
			const EntranceSegment::OwnedEntrance* owned30 = seg.ProcessedA(src, 30u, 31u, &src);
			Assert::IsNotNull(owned30);
			p3AcquireCount = 0;
			segHost.fieldAheadCalls = 0;
			segHost.engagedFallback.clear();
			const EntranceSegment::OwnedEntrance* owned31Extra = seg.ProcessedB(src, 31u, 30u);
			Assert::IsNotNull(owned31Extra);
			Assert::AreEqual(1, segHost.fieldAheadCalls,
				L"HIGH-1: motion-active Route4k must be stateful (StatelessNow()==false) and query FieldAhead");
			Assert::AreEqual(0, p3AcquireCount,
				L"HIGH-1: Path::Extra fallback after failed FieldAhead must gate kP3AnalysisField acquire OFF");
			Assert::IsTrue(seg.BAsAFor() != 30u,
				L"HIGH-1: failed FieldAhead must fall back to Role::B (never mark BAsAFor)");
			Assert::IsTrue(segHost.engagedFallback.find("degraded live maps") != std::string::npos &&
				segHost.engagedFallback.find("Path::Extra") != std::string::npos,
				Wide("NEW-02: Path::Extra motion-floor degradation must be surfaced visibly, got: " + segHost.engagedFallback).c_str());
			std::vector<float> px31Extra;
			Assert::IsTrue(DownloadFloats(gpu, owned31Extra->frame.planes[0].texture, px31Extra));
			float max31ExtraErrSafe = 0.0f;
			for (int y = 8; y < dh - 8; ++y)
				for (int x = 8; x < dw - 8; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					max31ExtraErrSafe = (std::max)(max31ExtraErrSafe, std::fabs(px31Extra[i] - safePx[i]));
				}
			Assert::IsTrue(max31ExtraErrSafe <= 2e-4f,
				(L"NEW-02 (N1.4): Path::Extra without live P3 must conservatively render at motionFloor=0.0 (safePx everywhere), errSafe=" +
					std::to_wstring(max31ExtraErrSafe)).c_str());

			// Frame 31's own ProcessedA must NOT reuse the un-motion-adapted Role::B entry: it acquires P3 and adapts!
			fc.seq = 31;
			fc.nextSeq = 32;
			Vpv::Hub::RecordCurrentFrame(fc);
			const EntranceSegment::OwnedEntrance* owned31Main = seg.ProcessedA(src, 31u, 32u, &src);
			Assert::IsNotNull(owned31Main);
			Assert::IsTrue(owned31Main != owned31Extra,
				L"HIGH-1: Role::B fallback must not poison Role::A for frame 31's own draw");
			Assert::IsTrue(p3AcquireCount >= 1,
				L"HIGH-1: frame 31's own ProcessedA must acquire kP3AnalysisField and apply motion adaptation");
			std::vector<float> px31Main;
			Assert::IsTrue(DownloadFloats(gpu, owned31Main->frame.planes[0].texture, px31Main));
			float max31LeftDiff = 0.0f, max31LeftErrSharp = 0.0f, max31ShearErrSafe = 0.0f, max31RightErrSafe = 0.0f;
			// On the 4-block-wide field (bw=4, B=16, 2x dst block = 32 px), bx=0 is pure stationary (x in [0, 16)
			// samples mpos.x <= 0.0 -> 100% bx=0 -> sharpPx), bx=1 (x in [48, 56), mpos.x in [1.0, 1.25]) sits on
			// the 4-neighbor cardinal shear boundary against bx=2 (dv=12 -> target=0.0 -> safePx), and bx=2..3
			// (x >= dw/2 + 8) are fast-moving (safePx).
			for (int y = 8; y < dh - 8; ++y)
			{
				for (int x = 8; x < 16; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					max31LeftDiff = (std::max)(max31LeftDiff, std::fabs(px31Main[i] - px31Extra[i]));
					max31LeftErrSharp = (std::max)(max31LeftErrSharp, std::fabs(px31Main[i] - sharpPx[i]));
				}
				for (int x = 48; x < 56; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					max31ShearErrSafe = (std::max)(max31ShearErrSafe, std::fabs(px31Main[i] - safePx[i]));
				}
				for (int x = dw / 2 + 8; x < dw - 8; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					max31RightErrSafe = (std::max)(max31RightErrSafe, std::fabs(px31Main[i] - safePx[i]));
				}
			}
			Assert::IsTrue(max31LeftDiff > 2e-3f && max31LeftErrSharp <= 2e-4f,
				(L"NEW-02 + HIGH-1: frame 31 Main pure stationary block bx=0 must render sharp and diverge from Path::Extra safe fallback, diff=" +
					std::to_wstring(max31LeftDiff) + L" errSharp=" + std::to_wstring(max31LeftErrSharp)).c_str());
			Assert::IsTrue(max31ShearErrSafe <= 2e-4f && max31RightErrSafe <= 2e-4f,
				(L"NEW-02 + HIGH-1: frame 31 Main shear-boundary bx=1 and fast right half must render safe, errShear=" +
					std::to_wstring(max31ShearErrSafe) + L" errRight=" + std::to_wstring(max31RightErrSafe)).c_str());

			// (d2) FieldAhead succeeds -> ProcessBAsA runs for frame 41, acquires P3, caches motion-adapted B as Role::A!
			fc.seq = 40;
			fc.nextSeq = 41;
			Vpv::Hub::RecordCurrentFrame(fc);
			segHost.fieldAheadReady = true;
			const EntranceSegment::OwnedEntrance* owned40 = seg.ProcessedA(src, 40u, 41u, &src);
			Assert::IsNotNull(owned40);
			p3AcquireCount = 0;
			segHost.fieldAheadCalls = 0;
			const EntranceSegment::OwnedEntrance* owned41BAsA = seg.ProcessedB(src, 41u, 40u);
			Assert::IsNotNull(owned41BAsA);
			Assert::AreEqual(1, segHost.fieldAheadCalls,
				L"HIGH-1: stateful motion-active ProcessedB must call FieldAhead");
			Assert::AreEqual(40ull, seg.BAsAFor(),
				L"HIGH-1: succeeded FieldAhead must run ProcessBAsA and record BAsAFor=40");
			Assert::IsTrue(p3AcquireCount >= 1,
				L"HIGH-1: ProcessBAsA must acquire kP3AnalysisField for ahead frame 41");
			std::vector<float> px41BAsA;
			Assert::IsTrue(DownloadFloats(gpu, owned41BAsA->frame.planes[0].texture, px41BAsA));
			float max41RightErrSafe = 0.0f, max41RightDiffNoMotion = 0.0f;
			for (int y = 8; y < dh - 8; ++y)
				for (int x = dw / 2 + 8; x < dw - 8; ++x)
				{
					const size_t i = static_cast<size_t>(y) * dw + x;
					max41RightErrSafe = (std::max)(max41RightErrSafe, std::fabs(px41BAsA[i] - safePx[i]));
					max41RightDiffNoMotion = (std::max)(max41RightDiffNoMotion, std::fabs(px41BAsA[i] - noMotionPx[i]));
				}
			Assert::IsTrue(max41RightErrSafe <= 2e-4f && max41RightDiffNoMotion > 2e-3f,
				(L"HIGH-1: Role::A from ProcessBAsA must carry motion-adapted B (safe on fast right half), errSafe=" +
					std::to_wstring(max41RightErrSafe) + L" diffNoMotion=" + std::to_wstring(max41RightDiffNoMotion)).c_str());

			// Frame 41's own ProcessedA reuses the exact Role::A ring entry with 0 extra P3 acquires!
			const int p3BeforeReuse = p3AcquireCount;
			fc.seq = 41;
			fc.nextSeq = 42;
			Vpv::Hub::RecordCurrentFrame(fc);
			const EntranceSegment::OwnedEntrance* reused41 = seg.ProcessedA(src, 41u, 42u, &src);
			Assert::IsTrue(reused41 == owned41BAsA,
				L"HIGH-1: frame 41 ProcessedA must reuse motion-adapted Role::A entry produced by ProcessBAsA");
			Assert::AreEqual(p3BeforeReuse, p3AcquireCount,
				L"HIGH-1: Role::A reuse must not re-run Route4k or re-acquire P3");
		}

		// NEW-01 (WARP GPU): registers the REAL Vpv::Regions::FillEdgeMapDefault owner fill over P13 SourcePlanes
		// on both full-range and limited-range 10-bit (P010-shifted r16) carriers:
		//  - Mild 6-code (8-bit equiv) stripe ripple (24 10-bit codes -> Sobel |G| = 96 -> grad < edgeLo = 8.0)
		//    must produce e == 0.0 so heavy P10g protects the grain (output == safePx);
		//  - Same-input negative control reproducing the pre-fix 4x inflation (1023/255 full, 876/219 limited)
		//    pushes grad into [24..28] > edgeLo, saturating H4 eg and overriding P10g grain protection;
		//  - True strong edge (200 10-bit codes -> grad > edgeHi = 40) still yields e == 1.0 (sharpPx).
		BEGIN_TEST_METHOD_ATTRIBUTE(FillEdgeMapDefaultTenBitScaleProtectsMildGrainFromEdgeSaturation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FillEdgeMapDefaultTenBitScaleProtectsMildGrainFromEdgeSaturation)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			const int bw = sw / 16, bh = sh / 16;
			pl_fmt r16 = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r16 && r32f && rgba32f);

			std::vector<float> p10gHeavy(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				p10gHeavy[i * 4u + 0u] = 400.0f;   // heavy grain -> g = grainFloor = 0.0
				p10gHeavy[i * 4u + 3u] = 1.0f;
			}
			pl_tex_params gp{};
			gp.w = bw; gp.h = bh; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = p10gHeavy.data();
			TexGuard p10gTex(gpu, pl_tex_create(gpu, &gp));
			Assert::IsNotNull(p10gTex.tex);

			Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
			VpSkeleton::SkeletonMemo memo;
			struct MemoCleanup {
				VpSkeleton::SkeletonMemo& m;
				Vpv::Skeleton::OwnerGpuDevice& d;
				~MemoCleanup() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(&m); d.Release(); }
			} memoCleanup{ memo, ownerDev };
			memo.SetHost(&memo);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 28);
			memo.SetGpuDevice(&ownerDev);
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == VpSkeleton::SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kEdgeMap, VpSkeleton::AcquireForm::Gpu,
				Vpv::Regions::kEdgeMapUnit,
				Vpv::Regions::MakeEdgeMapOwnerFill(Vpv::Regions::EdgeMapFillReserveBytes({ static_cast<uint32_t>(sw), static_cast<uint32_t>(sh) })))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 1.0f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.0f;
			cfg.safeAntiring = 0.0f;
			cfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			uint64_t seq = 500u;
			for (const enum pl_color_levels levels : { PL_COLOR_LEVELS_FULL, PL_COLOR_LEVELS_LIMITED })
			{
				const bool limited = (levels == PL_COLOR_LEVELS_LIMITED);
				// 2px vertical stripe with 24-code (10-bit) step -> real FillEdgeMapDefault outputs 4*24 = 96.0 (10-bit Sobel |G|):
				//   full-range:    grad = 96 * 0.25 * (255/1023) = 5.98 < edgeLo (8.0) -> e == 0.0
				//   limited-range: grad = 96 * 0.25 * (255/876)  = 6.99 < edgeLo (8.0) -> e == 0.0
				std::vector<uint16_t> mildY(static_cast<size_t>(sw) * sh, 0u);
				std::vector<uint16_t> strongY(static_cast<size_t>(sw) * sh, 0u);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
					{
						const uint16_t mCode = (((x / 2) & 1) != 0) ? 524u : 500u;
						const uint16_t sCode = (((x / 2) & 1) != 0) ? 600u : 400u;
						mildY[static_cast<size_t>(y) * sw + x] = static_cast<uint16_t>(mCode << 6);
						strongY[static_cast<size_t>(y) * sw + x] = static_cast<uint16_t>(sCode << 6);
					}
				pl_tex_params tp{};
				tp.w = sw; tp.h = sh; tp.format = r16; tp.sampleable = true; tp.initial_data = mildY.data();
				TexGuard mildTex(gpu, pl_tex_create(gpu, &tp));
				tp.initial_data = strongY.data();
				TexGuard strongTex(gpu, pl_tex_create(gpu, &tp));
				Assert::IsTrue(mildTex.tex && strongTex.tex);

				auto makeFrame = [&](pl_tex tx) -> pl_frame {
					pl_frame f{};
					f.num_planes = 1;
					f.planes[0].texture = tx;
					f.planes[0].components = 1;
					f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
					f.repr.sys = PL_COLOR_SYSTEM_BT_709;
					f.repr.levels = levels;
					f.repr.bits.sample_depth = 16;
					f.repr.bits.color_depth = 10;
					f.repr.bits.bit_shift = 6;
					f.color.primaries = PL_COLOR_PRIM_BT_709;
					f.color.transfer = PL_COLOR_TRC_GAMMA22;
					f.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
					return f;
				};
				const pl_frame mildFrame = makeFrame(mildTex.tex);
				const pl_frame strongFrame = makeFrame(strongTex.tex);

				auto acquireRealEdgeMap = [&](uint64_t frameSeq, const pl_frame& f) -> VpSkeleton::AcquireResult {
					Vpv::Capture::SourcePlaneSet set;
					set.seq = frameSeq;
					set.planes = 1;
					set.tex[0] = f.planes[0].texture;
					set.components[0] = 1;
					set.rgb = false;
					set.fullRange = !limited;
					set.sourceBits = 10;
					set.repr = f.repr;
					set.color = f.color;
					set.origin = "route4k NEW-01 FillEdgeMapDefault test";
					Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&memo, set));
					VpSkeleton::AcquireResult res = memo.Acquire(VpSkeleton::kEdgeMap, frameSeq, VpSkeleton::AcquireForm::Gpu);
					Assert::IsTrue(res.Ok() && res.gpu.Valid() && res.gpu.resource != nullptr,
						Wide("NEW-01: real FillEdgeMapDefault acquire failed: " + memo.LastCause(VpSkeleton::kEdgeMap)).c_str());
					return res;
				};

				const uint64_t mildSeq = seq++;
				VpSkeleton::AcquireResult mildEdgeRes = acquireRealEdgeMap(mildSeq, mildFrame);
				pl_tex mildEdgeTex = static_cast<pl_tex>(mildEdgeRes.gpu.resource);
				std::vector<float> mildEdgeData;
				Assert::IsTrue(DownloadSampledR32F(gpu, dev.dispatch, mildEdgeTex, mildEdgeData));
				float maxMildEdge = 0.0f;
				for (float v : mildEdgeData) maxMildEdge = (std::max)(maxMildEdge, v);
				Assert::IsTrue(maxMildEdge >= 90.0f && maxMildEdge <= 102.0f,
					(L"NEW-01 precondition: FillEdgeMapDefault must output 10-bit 4-sum Sobel ~96 codes, got " + std::to_wstring(maxMildEdge)).c_str());

				// Build sharp & safe references for mild stripe.
				ScalerPass::Module sharpRef, safeRef;
				ScalerGuard sg1(gpu, sharpRef), sg2(gpu, safeRef);
				const ScalerPass::Source spMild = { mildTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				ScalerPass::Settings st;
				st.filter = cfg.sharpFilter; st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
				st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.0f;
				pl_tex sharpMildTex = nullptr, safeMildTex = nullptr;
				Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spMild, dw, dh, st, sharpMildTex, 0));
				st.filter = cfg.safeFilter;
				Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spMild, dw, dh, st, safeMildTex, 0));
				std::vector<float> sharpMildPx, safeMildPx;
				Assert::IsTrue(DownloadFloats(gpu, sharpMildTex, sharpMildPx));
				Assert::IsTrue(DownloadFloats(gpu, safeMildTex, safeMildPx));
				float maxSharpSafeSep = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						maxSharpSafeSep = (std::max)(maxSharpSafeSep, std::fabs(sharpMildPx[i] - safeMildPx[i]));
					}
				Assert::IsTrue(maxSharpSafeSep > 1e-3f, L"NEW-01 precondition: Lanczos3 vs Hermite must diverge on mild stripe");

				// (a) Fixed 10-bit edgeCodeScale: mild ripple stays below edgeLo=8 -> e == 0 -> P10g grain protection holds (safePx).
				Route4k::Terms terms;
				terms.liveTermsRequested = true;
				terms.edgeTex = mildEdgeTex;
				terms.p10gTex = p10gTex.tex;
				terms.grainFloor = 0.0f;
				terms.p10gCodeToEightBit = 255.0f / 1023.0f;
				terms.p10gBlockPx = 16;
				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame outFixed{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, mildFrame, plan, cfg, outFixed, 0, terms));
				std::vector<float> fixedPx;
				Assert::IsTrue(DownloadFloats(gpu, outFixed.planes[0].texture, fixedPx));
				float maxFixedErrSafe = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						maxFixedErrSafe = (std::max)(maxFixedErrSafe, std::fabs(fixedPx[i] - safeMildPx[i]));
					}
				Assert::IsTrue(maxFixedErrSafe <= 2e-4f,
					(L"NEW-01: 10-bit FillEdgeMapDefault mild ripple must stay e==0 and preserve P10g grain protection (safePx), err=" +
						std::to_wstring(maxFixedErrSafe)).c_str());

				// (b) Same-input negative control: 4x inflated edge map (reproducing pre-fix edgeCodeScale = 0.25 / 0.25*255/219)
				//     forces grad ~24..28 > edgeLo=8 and defeats P10g grain protection under H4 polarity!
				const float preFixInflation = limited ? (876.0f / 219.0f) : (1023.0f / 255.0f);
				std::vector<float> inflatedEdge(mildEdgeData.size());
				for (size_t i = 0; i < mildEdgeData.size(); ++i)
					inflatedEdge[i] = mildEdgeData[i] * preFixInflation;
				pl_tex_params iep{};
				iep.w = sw; iep.h = sh; iep.format = r32f; iep.sampleable = true; iep.initial_data = inflatedEdge.data();
				TexGuard inflatedEdgeTex(gpu, pl_tex_create(gpu, &iep));
				Assert::IsNotNull(inflatedEdgeTex.tex);
				Route4k::Terms inflatedTerms = terms;
				inflatedTerms.edgeTex = inflatedEdgeTex.tex;
				pl_frame outInflated{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, mildFrame, plan, cfg, outInflated, 1, inflatedTerms));
				std::vector<float> inflatedPx;
				Assert::IsTrue(DownloadFloats(gpu, outInflated.planes[0].texture, inflatedPx));
				float maxInflatedDiffSafe = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						maxInflatedDiffSafe = (std::max)(maxInflatedDiffSafe, std::fabs(inflatedPx[i] - safeMildPx[i]));
					}
				Assert::IsTrue(maxInflatedDiffSafe > 5e-4f,
					(L"NEW-01 negative control: pre-fix 4x gradient inflation must override P10g and break grain protection, diff=" +
						std::to_wstring(maxInflatedDiffSafe)).c_str());

				// (c) True strong edge (200 10-bit codes -> grad ~50..58 > edgeHi=40) still reaches e == 1.0 -> sharpPx!
				const uint64_t strongSeq = seq++;
				VpSkeleton::AcquireResult strongEdgeRes = acquireRealEdgeMap(strongSeq, strongFrame);
				pl_tex strongEdgeTex = static_cast<pl_tex>(strongEdgeRes.gpu.resource);
				const ScalerPass::Source spStrong = { strongTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				st.filter = cfg.sharpFilter;
				pl_tex sharpStrongTex = nullptr, safeStrongTex = nullptr;
				Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spStrong, dw, dh, st, sharpStrongTex, 1));
				st.filter = cfg.safeFilter;
				Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spStrong, dw, dh, st, safeStrongTex, 1));
				std::vector<float> sharpStrongPx, safeStrongPx;
				Assert::IsTrue(DownloadFloats(gpu, sharpStrongTex, sharpStrongPx));
				Assert::IsTrue(DownloadFloats(gpu, safeStrongTex, safeStrongPx));
				Route4k::Terms strongTerms = terms;
				strongTerms.edgeTex = strongEdgeTex;
				pl_frame outStrong{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, strongFrame, plan, cfg, outStrong, 2, strongTerms));
				std::vector<float> strongPx;
				Assert::IsTrue(DownloadFloats(gpu, outStrong.planes[0].texture, strongPx));
				float maxStrongErrSharp = 0.0f, maxStrongDiffSafe = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						maxStrongErrSharp = (std::max)(maxStrongErrSharp, std::fabs(strongPx[i] - sharpStrongPx[i]));
						maxStrongDiffSafe = (std::max)(maxStrongDiffSafe, std::fabs(strongPx[i] - safeStrongPx[i]));
					}
				Assert::IsTrue(maxStrongErrSharp <= 2e-4f && maxStrongDiffSafe > 2e-3f,
					(L"NEW-01: genuine strong edge must saturate e==1.0 and render sharp, errSharp=" +
						std::to_wstring(maxStrongErrSharp) + L" diffSafe=" + std::to_wstring(maxStrongDiffSafe)).c_str());

				mildEdgeRes = VpSkeleton::AcquireResult();
				strongEdgeRes = VpSkeleton::AcquireResult();
				memo.OnSeal(mildSeq);
				memo.OnSeal(strongSeq);
			}
		}

		// NEW-02 (WARP GPU): verifies conservative floor fallbacks (grainFloor / HybridBlend::MotionTerm(false, ...))
		// and visible Fallback()/Status() telemetry whenever live kP10gGrainLevel or kP3AnalysisField is absent/gated
		// (even when kEdgeMap succeeds!), contrasted against a complete-live-maps positive control.
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveModeMissingP10gAndP3FallBackToFloorsAndSurfaceVisibleTelemetry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveModeMissingP10gAndP3FallBackToFloorsAndSurfaceVisibleTelemetry)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			const int bw = sw / 16, bh = sh / 16;
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r32f && rgba32f);

			std::vector<float> yIn(static_cast<size_t>(sw) * sh, 0.5f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yIn[static_cast<size_t>(y) * sw + x] = (((x / 2) + (y / 2)) & 1) ? 0.75f : 0.25f;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = r32f; tp.sampleable = true; tp.initial_data = yIn.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &tp));

			std::vector<float> edgeZero(static_cast<size_t>(sw) * sh, 0.0f);
			tp.initial_data = edgeZero.data();
			TexGuard edgeZeroTex(gpu, pl_tex_create(gpu, &tp));

			std::vector<float> p10gZero(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			std::vector<float> fieldSteady(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				p10gZero[i * 4u + 3u] = 1.0f;
				fieldSteady[i * 4u + 2u] = 1.0f;
			}
			pl_tex_params gp{};
			gp.w = bw; gp.h = bh; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = p10gZero.data();
			TexGuard p10gZeroTex(gpu, pl_tex_create(gpu, &gp));
			gp.initial_data = fieldSteady.data();
			TexGuard fieldSteadyTex(gpu, pl_tex_create(gpu, &gp));
			float trustVal = 1.0f;
			pl_tex_params trp{};
			trp.w = 1; trp.h = 1; trp.format = r32f; trp.sampleable = true; trp.initial_data = &trustVal;
			TexGuard trustTex(gpu, pl_tex_create(gpu, &trp));
			Assert::IsTrue(yTex.tex && edgeZeroTex.tex && p10gZeroTex.tex && fieldSteadyTex.tex && trustTex.tex);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 1.0f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.0f;
			cfg.safeAntiring = 0.0f;
			cfg.preferFloat32 = true;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			ScalerPass::Module sharpRef, safeRef;
			ScalerGuard sg1(gpu, sharpRef), sg2(gpu, safeRef);
			const ScalerPass::Source spSrc = { yTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			ScalerPass::Settings st;
			st.filter = cfg.sharpFilter; st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
			st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.0f;
			pl_tex sharpTex = nullptr, safeTex = nullptr;
			Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, sharpTex, 0));
			st.filter = cfg.safeFilter;
			Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, safeTex, 0));
			std::vector<float> sharpPx, safePx;
			Assert::IsTrue(DownloadFloats(gpu, sharpTex, sharpPx));
			Assert::IsTrue(DownloadFloats(gpu, safeTex, safePx));

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = yTex.tex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_FULL;
			src.color.primaries = PL_COLOR_PRIM_BT_709;
			src.color.transfer = PL_COLOR_TRC_GAMMA22;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			auto checkWeight = [&](const std::vector<float>& got, float expectedW, const wchar_t* label) {
				float maxErr = 0.0f, maxDiffSharp = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						const float want = HybridBlend::BlendLuma(sharpPx[i], safePx[i], expectedW);
						maxErr = (std::max)(maxErr, std::fabs(got[i] - want));
						maxDiffSharp = (std::max)(maxDiffSharp, std::fabs(got[i] - sharpPx[i]));
					}
				Assert::IsTrue(maxErr <= 2e-4f, (std::wstring(label) + L" parity err=" + std::to_wstring(maxErr)).c_str());
				if (expectedW < 0.99f)
					Assert::IsTrue(maxDiffSharp > 2e-3f,
						(std::wstring(label) + L" negative control: must diverge from inverted full-sharp 1.0, diff=" + std::to_wstring(maxDiffSharp)).c_str());
			};

			Route4k::Module mod;
			Route4kGuard guard(gpu, mod);

			// (a) kEdgeMap succeeds while kP10gGrainLevel is absent -> MUST lean to grainFloor=0.4 (NOT 1.0) and engage Fallback().
			{
				Route4k::Terms t;
				t.liveTermsRequested = true;
				t.edgeTex = edgeZeroTex.tex;
				t.p10gMissingWhy = "no_owner_fill";
				t.grainFloor = 0.4f;
				t.motionStrength = 0.0f;
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, t));
				std::vector<float> px;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
				checkWeight(px, 0.4f, L"NEW-02 (a) missing P10g -> grainFloor");
				const FallbackCatalog::Decision fb = mod.Fallback();
				Assert::IsTrue(fb.engaged, L"NEW-02 (a): missing P10g must engage Fallback() even when kEdgeMap succeeded");
				Assert::IsTrue(fb.reason.find("kP10gGrainLevel") != std::string::npos && fb.reason.find("grain_floor") != std::string::npos,
					Wide("NEW-02 (a) fallback reason: " + fb.reason).c_str());
				Assert::IsTrue(mod.Status().find("degraded live maps") != std::string::npos &&
					mod.Status().find("live e/g/m") == std::string::npos,
					Wide("NEW-02 (a) status must report degraded live maps, got: " + mod.Status()).c_str());
			}

			// (a2) Audit #671 LOW-02: absent kEdgeMap in live-map mode forces e = 0.0f even when cfg.edgeTerm = 1.0f,
			//      matching "kEdgeMap unavailable (e=0)" telemetry so grainFloor = 0.4f is not overridden by static cfg.edgeTerm.
			{
				Route4k::Config nonDefaultEdgeCfg = cfg;
				nonDefaultEdgeCfg.edgeTerm = 1.0f;
				Route4k::Terms t;
				t.liveTermsRequested = true;
				t.grainFloor = 0.4f;
				t.motionStrength = 0.0f;
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, nonDefaultEdgeCfg, out, 0, t));
				std::vector<float> px;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
				checkWeight(px, 0.4f, L"LOW-02 absent kEdgeMap forces e=0 despite cfg.edgeTerm=1");
				const FallbackCatalog::Decision fb = mod.Fallback();
				Assert::IsTrue(fb.engaged && fb.reason.find("kEdgeMap unavailable (e=0)") != std::string::npos,
					Wide("LOW-02 fallback reason: " + fb.reason).c_str());
			}

			// (b) kEdgeMap + kP10gGrainLevel (zero grain -> g=1) succeed while kP3AnalysisField is absent ->
			//     MUST resolve to HybridBlend::MotionTerm(false, 1, motionFloor=0.25, motionStrength=1.0) = 0.25 and engage Fallback().
			{
				Route4k::Terms t;
				t.liveTermsRequested = true;
				t.edgeTex = edgeZeroTex.tex;
				t.p10gTex = p10gZeroTex.tex;
				t.motionStrength = 1.0f;
				t.motionFloor = 0.25f;
				t.motionMissingWhy = "owner_declined";
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 1, t));
				std::vector<float> px;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
				checkWeight(px, HybridBlend::MotionTerm(false, 1.0f, 0.25f, 1.0f), L"NEW-02 (b) missing P3 -> motionFloor");
				const FallbackCatalog::Decision fb = mod.Fallback();
				Assert::IsTrue(fb.engaged && fb.reason.find("kP3AnalysisField") != std::string::npos && fb.reason.find("motion_floor") != std::string::npos,
					Wide("NEW-02 (b) fallback reason: " + fb.reason).c_str());
			}

			// (c) Partial motionStrength = 0.5 with field present but frameTrust == nullptr -> MotionTerm(false, 1, 0, 0.5) = 0.5.
			{
				Route4k::Terms t;
				t.liveTermsRequested = true;
				t.edgeTex = edgeZeroTex.tex;
				t.p10gTex = p10gZeroTex.tex;
				t.field = fieldSteadyTex.tex;
				t.frameTrust = nullptr;
				t.motionStrength = 0.5f;
				t.motionFloor = 0.0f;
				t.motionMissingWhy = "P3 frameTrust missing";
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 2, t));
				std::vector<float> px;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
				checkWeight(px, HybridBlend::MotionTerm(false, 1.0f, 0.0f, 0.5f), L"NEW-02 (c) missing trust -> MotionTerm(false)");
				Assert::IsTrue(mod.Fallback().engaged && mod.Fallback().reason.find("P3 frameTrust missing") != std::string::npos);
			}

			// (d) Positive control: all 3 live maps (kEdgeMap + kP10gGrainLevel + stationary P3) succeed -> Fallback() released, Status() says live e/g/m.
			{
				Route4k::Terms t;
				t.liveTermsRequested = true;
				t.edgeTex = edgeZeroTex.tex;
				t.p10gTex = p10gZeroTex.tex;
				t.field = fieldSteadyTex.tex;
				t.frameTrust = trustTex.tex;
				t.sequence = 700u;
				t.deliveredW = sw;
				t.deliveredH = sh;
				t.motionStrength = 1.0f;
				t.motionFloor = 0.0f;
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, t));
				std::vector<float> px;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
				checkWeight(px, 1.0f, L"NEW-02 (d) all live maps valid -> full sharp");
				Assert::IsFalse(mod.Fallback().engaged, Wide("NEW-02 (d) all live maps valid must release Fallback(): " + mod.Fallback().reason).c_str());
				Assert::IsTrue(mod.Status().find("live e/g/m") != std::string::npos, Wide("NEW-02 (d) status: " + mod.Status()).c_str());
			}
		}

		// NEW-04 (WARP GPU): verifies EntranceSegment Route4k planKey, EpochFor, and RingKeyFor hash
		// filter.B, filter.C, cfg.wBase, and cfg.safeAntiring so live switches between "bicubic" (B=0, C=0.5)
		// and "mitchell" (B=1/3, C=1/3) — both Kind::Bicubic with radius=2 — invalidate entrance cache, ring cache,
		// and failKey without calling Invalidate().
		BEGIN_TEST_METHOD_ATTRIBUTE(EntranceSegmentBicubicVsMitchellAndWBaseInvalidatePlanEpochAndRingKeys)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EntranceSegmentBicubicVsMitchellAndWBaseInvalidatePlanEpochAndRingKeys)
		{
			struct LiveMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* targetHost = nullptr;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				const char* Name() const override { return "test.route4k_key_invalidation_memo"; }
				void* Query(const char* id) override
				{
					return (id && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == targetHost && memo) { fm.memo = memo; fm.host = h; fm.seq = seq; }
					return fm;
				}
			};
			struct WarpSegHost final : public EntranceSegment::Host
			{
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				int stageRuns = 0;
				WarpSegHost(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d) {}
				pl_gpu Gpu() const override { return gpu; }
				pl_dispatch Dispatch() override { return dispatch; }
				void EngageFallback(const std::string&, const std::string&) override {}
				void ReleaseFallback(const std::string&) override {}
				bool FieldAhead(uint64_t, uint64_t, std::string&) override { return true; }
				Field FieldOf(uint64_t) const override { return Field(); }
				NextUpload Next() const override { return NextUpload(); }
				void OnStagesRun() override { ++stageRuns; }
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create WARP libplacebo device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			const int bw = sw / 16, bh = sh / 16;
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR | PL_FMT_CAP_RENDERABLE));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r32f && rgba32f);

			std::vector<float> yIn(static_cast<size_t>(sw) * sh, 0.5f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yIn[static_cast<size_t>(y) * sw + x] = (((x / 2) + (y / 2)) & 1) ? 0.85f : 0.15f;
			pl_tex_params tp{};
			tp.w = sw; tp.h = sh; tp.format = r32f; tp.sampleable = true; tp.renderable = true; tp.initial_data = yIn.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &tp));

			std::vector<float> p10gZero(static_cast<size_t>(bw) * bh * 4u, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
				p10gZero[i * 4u + 3u] = 1.0f;
			pl_tex_params gp{};
			gp.w = bw; gp.h = bh; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = p10gZero.data();
			TexGuard p10gZeroTex(gpu, pl_tex_create(gpu, &gp));
			Assert::IsTrue(yTex.tex && p10gZeroTex.tex);

			// Independent ScalerPass references for bicubic (B=0, C=0.5), mitchell (B=1/3, C=1/3), lanczos3, and hermite.
			ScalerPass::Module refMod;
			ScalerGuard refGuard(gpu, refMod);
			const ScalerPass::Source spSrc = { yTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			auto renderRef = [&](const char* tok, float ar) -> std::vector<float> {
				ScalerPass::Settings st;
				Assert::IsTrue(Route4k::ParseKernel(tok, st.filter));
				st.axis = ScalerPass::Axis::Both; st.plane = ScalerPass::Plane::Luma;
				st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = ar;
				pl_tex outTex = nullptr;
				Assert::IsTrue(refMod.Apply(gpu, dev.dispatch, spSrc, dw, dh, st, outTex, 0));
				std::vector<float> px;
				Assert::IsTrue(DownloadFloats(gpu, outTex, px));
				return px;
			};
			const std::vector<float> refBicubic = renderRef("bicubic", 0.0f);
			const std::vector<float> refMitchell = renderRef("mitchell", 0.0f);
			const std::vector<float> refLanczos = renderRef("lanczos3", 0.0f);
			const std::vector<float> refHermite = renderRef("hermite", 0.5f);

			// Confirm bicubic and mitchell share Kind::Bicubic + radius=2 yet diverge visibly in output!
			ScalerKernels::Spec spBi, spMi;
			Assert::IsTrue(Route4k::ParseKernel("bicubic", spBi) && Route4k::ParseKernel("mitchell", spMi));
			Assert::IsTrue(spBi.kind == spMi.kind && spBi.radius == spMi.radius && (spBi.B != spMi.B || spBi.C != spMi.C));
			float refBiMiDiff = 0.0f;
			for (size_t i = 0; i < refBicubic.size(); ++i)
				refBiMiDiff = (std::max)(refBiMiDiff, std::fabs(refBicubic[i] - refMitchell[i]));
			Assert::IsTrue(refBiMiDiff > 5e-3f, L"NEW-04 precondition: bicubic and mitchell must produce visibly distinct outputs");

			int hostTag = 0;
			auto memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(false);
			memo->SetGpuBudget(false, 0);
			VpSkeleton::OwnerFill p10gFill;
			p10gFill.variantAxes = 0; p10gFill.view = true; p10gFill.frameScoped = true; p10gFill.renderThreadOnly = true;
			p10gFill.fill = [&](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				auto facts = std::make_shared<GrainSplit::LevelGpu::P10gFacts>();
				facts->sourceBits = 10; facts->blockPx = 16; facts->codeToEightBit = 255.0 / 1023.0;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(p10gZeroTex.tex));
				out.gpu.textureSet = GrainSplit::LevelGpu::P10gFactsTag();
				out.gpu.width = static_cast<uint32_t>(bw); out.gpu.height = static_cast<uint32_t>(bh);
				out.gpu.keepAlive = facts;
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
				return true;
			};
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP10gGrainLevel, VpSkeleton::AcquireForm::Gpu,
				"repair/grain_split", std::move(p10gFill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			auto* hubMod = new LiveMemoDemand();
			hubMod->targetHost = &hostTag;
			hubMod->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(hubMod));
			struct HubGuard {
				const void* h;
				~HubGuard()
				{
					Vpv::Hub::ForgetCurrentFrame(h);
					Vpv::Hub::ResetThisThreadFrameForTesting();
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			} hubGuard{ &hostTag };

			WarpSegHost segHost(gpu, dev.dispatch);
			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::ScalingRoute4k, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingRoute4k, true);
			bool entranceOnce = true;
			double rebaseF = 1.0, rebaseFX = 1.0, fromF = 1.0, fromFX = 1.0, debandThr = 0.0;
			VpDebander::Params debandP{};
			DetailPulse::Params pulseP{};
			TextureRestore::Params restoreP{};
			bool pulseRuns = false, restoreRuns = false;
			std::string pulseInact, restoreInact;
			uint64_t pulseAhead = 0;
			EntranceSegment::Bindings bind{};
			bind.slots = &slots; bind.entranceOnceSetting = &entranceOnce;
			bind.rebaseFactor = &rebaseF; bind.rebaseFactorX = &rebaseFX;
			bind.rebaseFromFactor = &fromF; bind.rebaseFromFactorX = &fromFX;
			bind.debandThreshold = &debandThr; bind.vpDebandParams = &debandP;
			bind.detailPulseParams = &pulseP; bind.textureRestoreParams = &restoreP;
			bind.detailPulseRuns = &pulseRuns; bind.textureRestoreRuns = &restoreRuns;
			bind.detailPulseInactive = &pulseInact; bind.textureRestoreInactive = &restoreInact;
			bind.detailPulseAheadSequence = &pulseAhead;

			EntranceSegment::Segment seg(segHost, bind);
			struct SegGuard { EntranceSegment::Segment& s; pl_gpu g; ~SegGuard() { s.ReleaseDevice(g); } } segGuard{ seg, gpu };

			pl_frame src{};
			src.num_planes = 1;
			src.planes[0].texture = yTex.tex; src.planes[0].components = 1; src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709; src.repr.levels = PL_COLOR_LEVELS_FULL;
			src.color.primaries = PL_COLOR_PRIM_BT_709; src.color.transfer = PL_COLOR_TRC_GAMMA22;
			src.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			const pl_rect2df targetCrop{ 0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh) };

			RendererExtension::FrameContext fc{};
			fc.host = &hostTag; fc.phase = RendererExtension::FramePhase::Entrance; fc.seq = 100; fc.nextSeq = 101;
			Vpv::Hub::RecordCurrentFrame(fc);

			AdaptiveDownscale::Settings ad;
			ad.motionStrength = 0.0f;
			ad.grainFloor = 0.0f;

			// (a1) RingKeyFor (ProcessedA with entranceOnce=true): switch "bicubic" -> "mitchell" WITHOUT Invalidate()!
			// Note: EntranceStages::Ring::Claim recycles the (seq, Role::A) slot in-place on a key miss, so verify
			// cache hit vs cache miss via host OnStagesRun() counts + before/after rendered pixel downloads.
			seg.PlanRoute4k("always_4k", "bicubic", "bicubic", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 1.0);
			const int runsBeforeRingBi = segHost.stageRuns;
			const EntranceSegment::OwnedEntrance* ownedBi = seg.ProcessedA(src, 100u, 101u, &src);
			Assert::IsNotNull(ownedBi);
			Assert::AreEqual(runsBeforeRingBi + 1, segHost.stageRuns, L"NEW-04 precondition: initial bicubic ProcessedA runs stages");
			std::vector<float> pxRingBi;
			Assert::IsTrue(DownloadFloats(gpu, ownedBi->frame.planes[0].texture, pxRingBi));
			// Positive cache-hit control: repeat identical bicubic plan hits Ring without re-running stages.
			const EntranceSegment::OwnedEntrance* ownedBiHit = seg.ProcessedA(src, 100u, 101u, &src);
			Assert::IsTrue(ownedBiHit == ownedBi && segHost.stageRuns == runsBeforeRingBi + 1,
				L"NEW-04 control: identical bicubic plan hits Ring cache (0 extra stage runs)");

			seg.PlanRoute4k("always_4k", "mitchell", "mitchell", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 1.0);
			const EntranceSegment::OwnedEntrance* ownedMi = seg.ProcessedA(src, 100u, 101u, &src);
			Assert::IsNotNull(ownedMi);
			Assert::AreEqual(runsBeforeRingBi + 2, segHost.stageRuns,
				L"NEW-04: RingKeyFor must miss on bicubic -> mitchell without Invalidate() and re-run stages");
			std::vector<float> pxRingMi;
			Assert::IsTrue(DownloadFloats(gpu, ownedMi->frame.planes[0].texture, pxRingMi));

			// (a2) EpochFor (entranceCache with entranceOnce=false on seq 101): switch "bicubic" -> "mitchell" WITHOUT Invalidate()!
			entranceOnce = false;
			fc.seq = 101; fc.nextSeq = 102;
			Vpv::Hub::RecordCurrentFrame(fc);
			EntranceSegment::Request reqEpoch{};
			reqEpoch.path = EntranceSegment::Path::Main; reqEpoch.sequence = 101u; reqEpoch.source = &src; reqEpoch.image = &src;
			seg.PlanRoute4k("always_4k", "bicubic", "bicubic", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 1.0);
			const int runsBeforeEpochBi = segHost.stageRuns;
			pl_frame outMainBi = src;
			Assert::IsTrue(seg.Run(reqEpoch, outMainBi));
			Assert::AreEqual(runsBeforeEpochBi + 1, segHost.stageRuns, L"NEW-04 precondition: initial bicubic Run executes stages");
			std::vector<float> pxMainBi;
			Assert::IsTrue(DownloadFloats(gpu, outMainBi.planes[0].texture, pxMainBi));
			pl_frame outMainBiHit = src;
			Assert::IsTrue(seg.Run(reqEpoch, outMainBiHit));
			Assert::AreEqual(runsBeforeEpochBi + 1, segHost.stageRuns,
				L"NEW-04 control: identical bicubic plan hits entranceCache (0 extra stage runs)");

			seg.PlanRoute4k("always_4k", "mitchell", "mitchell", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 1.0);
			pl_frame outMainMi = src;
			Assert::IsTrue(seg.Run(reqEpoch, outMainMi));
			Assert::AreEqual(runsBeforeEpochBi + 2, segHost.stageRuns,
				L"NEW-04: EpochFor must miss on bicubic -> mitchell without Invalidate() and re-run stages");
			std::vector<float> pxMainMi;
			Assert::IsTrue(DownloadFloats(gpu, outMainMi.planes[0].texture, pxMainMi));
			entranceOnce = true;

			auto maxDiff = [](const std::vector<float>& a, const std::vector<float>& b) {
				float m = 0.0f;
				for (size_t i = 0; i < a.size(); ++i) m = (std::max)(m, std::fabs(a[i] - b[i]));
				return m;
			};
			Assert::IsTrue(maxDiff(pxRingBi, refBicubic) <= 2e-4f, L"NEW-04: bicubic Ring output matches ScalerPass(bicubic)");
			Assert::IsTrue(maxDiff(pxRingMi, refMitchell) <= 2e-4f, L"NEW-04: mitchell Ring output matches ScalerPass(mitchell)");
			Assert::IsTrue(maxDiff(pxRingMi, pxRingBi) > 5e-3f, L"NEW-04: RingKeyFor switch bicubic->mitchell updates rendered output");
			Assert::IsTrue(maxDiff(pxMainBi, refBicubic) <= 2e-4f && maxDiff(pxMainMi, refMitchell) <= 2e-4f && maxDiff(pxMainMi, pxMainBi) > 5e-3f,
				L"NEW-04: EpochFor entrance cache must distinguish bicubic vs mitchell without Invalidate()");

			// (b) Live wBase switch (1.0 -> 0.4) WITHOUT Invalidate() must invalidate RingKeyFor and re-render!
			fc.seq = 102; fc.nextSeq = 103;
			Vpv::Hub::RecordCurrentFrame(fc);
			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 1.0);
			const int runsBeforeW1 = segHost.stageRuns;
			const EntranceSegment::OwnedEntrance* ownedW1 = seg.ProcessedA(src, 102u, 103u, &src);
			Assert::IsNotNull(ownedW1);
			Assert::AreEqual(runsBeforeW1 + 1, segHost.stageRuns);
			std::vector<float> pxW1;
			Assert::IsTrue(DownloadFloats(gpu, ownedW1->frame.planes[0].texture, pxW1));
			Assert::IsTrue(maxDiff(pxW1, refLanczos) <= 2e-4f, L"NEW-04 precondition: wBase=1.0 ring entry matches refLanczos");
			const EntranceSegment::OwnedEntrance* ownedW1Hit = seg.ProcessedA(src, 102u, 103u, &src);
			Assert::IsTrue(ownedW1Hit == ownedW1 && segHost.stageRuns == runsBeforeW1 + 1,
				L"NEW-04 control: identical wBase=1.0 hits Ring cache");

			seg.PlanRoute4k("always_4k", "lanczos3", "hermite", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 0.4);
			const EntranceSegment::OwnedEntrance* ownedW04 = seg.ProcessedA(src, 102u, 103u, &src);
			Assert::IsNotNull(ownedW04);
			Assert::AreEqual(runsBeforeW1 + 2, segHost.stageRuns,
				L"NEW-04: RingKeyFor must miss when cfg.wBase changes (1.0 -> 0.4) without Invalidate()");
			std::vector<float> pxW04;
			Assert::IsTrue(DownloadFloats(gpu, ownedW04->frame.planes[0].texture, pxW04));
			float maxW04Err = 0.0f;
			for (size_t i = 0; i < pxW04.size(); ++i)
				maxW04Err = (std::max)(maxW04Err, std::fabs(pxW04[i] - HybridBlend::BlendLuma(refLanczos[i], refHermite[i], 0.4f)));
			Assert::IsTrue(maxW04Err <= 2e-4f && maxDiff(pxW04, pxW1) > 2e-3f,
				(L"NEW-04: wBase=0.4 ring entry must match w=0.4 blend and diverge from wBase=1.0, err=" + std::to_wstring(maxW04Err)).c_str());

			// (c) planKey / failKey reset: Main failure latched on "bicubic" stays latched on re-plan of "bicubic"
			//     (negative control) and IMMEDIATELY clears when switching to "mitchell"!
			fc.seq = 104; fc.nextSeq = 105;
			Vpv::Hub::RecordCurrentFrame(fc);
			seg.PlanRoute4k("always_4k", "bicubic", "bicubic", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 1.0);
			Assert::AreEqual(2.0, seg.PostScalingFactorX(), 1e-6);
			pl_frame badSrc = src;
			badSrc.num_planes = 2;
			badSrc.planes[1].texture = nullptr;   // triggers Route4k::Apply failure ("plane 1 is not sampleable")
			EntranceSegment::Request reqFail{};
			reqFail.path = EntranceSegment::Path::Main; reqFail.sequence = 104u; reqFail.source = &badSrc; reqFail.image = &badSrc;
			pl_frame outFail = badSrc;
			Assert::IsTrue(seg.Run(reqFail, outFail));
			Assert::AreEqual(1.0, seg.PostScalingFactorX(), 1e-6, L"NEW-04 precondition: Route4k failure drops PostScalingFactor to 1.0");

			// Negative control: identical "bicubic" planKey keeps failKey latched.
			seg.PlanRoute4k("always_4k", "bicubic", "bicubic", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 1.0);
			Assert::AreEqual(1.0, seg.PostScalingFactorX(), 1e-6, L"NEW-04 negative control: identical bicubic planKey keeps failKey latched");

			// Switching to "mitchell" produces a distinct planKey -> resets mainFailed -> PostScalingFactor recovers to 2.0!
			seg.PlanRoute4k("always_4k", "mitchell", "mitchell", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, &ad, 1.0f / 24.0f, 1.0);
			Assert::AreEqual(2.0, seg.PostScalingFactorX(), 1e-6,
				L"NEW-04: switching bicubic -> mitchell must produce distinct planKey and clear latched failKey");
			EntranceSegment::Request reqRec{};
			reqRec.path = EntranceSegment::Path::Main; reqRec.sequence = 104u; reqRec.source = &src; reqRec.image = &src;
			pl_frame outRec = src;
			Assert::IsTrue(seg.Run(reqRec, outRec));
			std::vector<float> pxRec;
			Assert::IsTrue(DownloadFloats(gpu, outRec.planes[0].texture, pxRec));
			Assert::IsTrue(maxDiff(pxRec, refMitchell) <= 2e-4f, L"NEW-04: recovered mitchell frame renders Mitchell accurately");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Step6BPhysicsPhaseSourceNyquistGateP17FocusAndFloatCodeUnitGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step6BPhysicsPhaseSourceNyquistGateP17FocusAndFloatCodeUnitGpu)
		{
			GpuDevice rig;
			Assert::IsTrue(rig.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = rig.Gpu();

			const pl_fmt f32Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_BLITTABLE));
			const pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(f32Fmt);
			Assert::IsNotNull(rgba32f);

			// 1) B-13 Float CodeUnit bit-shift preservation check:
			{
				const float one = 0.5f;
				pl_tex_params tp{};
				tp.w = 4; tp.h = 4; tp.format = f32Fmt; tp.sampleable = true; tp.initial_data = &one;
				TexGuard fltTex(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(fltTex.tex);

				pl_bit_encoding zeroBits{};
				Assert::AreEqual(1.0 / 1023.0, VpvGpu::CodeUnit(fltTex.tex, zeroBits, 10), 1e-12,
					L"Pure nominal float texture (sample_depth==0) must keep 1/(2^colorDepth - 1)");

				pl_bit_encoding p010Bits{};
				p010Bits.sample_depth = 16; p010Bits.color_depth = 10; p010Bits.bit_shift = 6;
				Assert::AreEqual(64.0 / 65535.0, VpvGpu::CodeUnit(fltTex.tex, p010Bits, 10), 1e-12,
					L"Float-resampled P010 (sample_depth=16, bit_shift=6) must preserve 64/65535 LSB scale");

				pl_bit_encoding p012Bits{};
				p012Bits.sample_depth = 16; p012Bits.color_depth = 12; p012Bits.bit_shift = 4;
				Assert::AreEqual(16.0 / 65535.0, VpvGpu::CodeUnit(fltTex.tex, p012Bits, 12), 1e-12,
					L"Float-resampled P012 (sample_depth=16, bit_shift=4) must preserve 16/65535 LSB scale");
			}

			// 2) Route4k::Module::Apply with P14g SourceNyquistGate (codedRatio=0.5 vs native 1.0), 16-bit RGBA16F motionMap,
			//    R4K_PHYSICS_MOTION, P17 focusRG16, and edgeIsStageEightBit normalization:
			const int sw = 64, sh = 64;
			std::vector<float> srcY(static_cast<size_t>(sw * sh), 0.5f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					srcY[static_cast<size_t>(y * sw + x)] = 0.50f + 0.35f * std::sin(static_cast<float>(x) * 2.55f) * std::cos(static_cast<float>(y) * 2.35f);

			pl_tex_params yp{};
			yp.w = sw; yp.h = sh; yp.format = f32Fmt; yp.sampleable = true; yp.storable = true; yp.blit_src = true; yp.initial_data = srcY.data();
			TexGuard lumaTex(gpu, pl_tex_create(gpu, &yp));
			Assert::IsNotNull(lumaTex.tex);

			const int bw = sw / 16, bh = sh / 16; // 4 x 4 blocks
			std::vector<float> edge8Bit(static_cast<size_t>(bw * bh), 128.0f); // 4-sum 8-bit EdgeMapStageKey codes -> *0.25 = 32.0 inside [8, 40]
			std::vector<float> p10gZero(static_cast<size_t>(bw * bh), 0.0f);
			std::vector<float> fieldPan(static_cast<size_t>(bw * bh * 4), 0.0f);
			for (int i = 0; i < bw * bh; ++i)
			{
				fieldPan[static_cast<size_t>(i * 4 + 0)] = 0.20f; // 0.20 px/f on 64px @ 24fps = 0.075 H/s < speedLo (0.10)
				fieldPan[static_cast<size_t>(i * 4 + 2)] = 1.0f;
			}
			pl_tex_params ep{};
			ep.w = bw; ep.h = bh; ep.format = f32Fmt; ep.sampleable = true; ep.initial_data = edge8Bit.data();
			TexGuard edgeTex(gpu, pl_tex_create(gpu, &ep));
			ep.initial_data = p10gZero.data();
			TexGuard p10gTex(gpu, pl_tex_create(gpu, &ep));

			pl_tex_params fp{};
			fp.w = bw; fp.h = bh; fp.format = rgba32f; fp.sampleable = true; fp.initial_data = fieldPan.data();
			TexGuard fieldTex(gpu, pl_tex_create(gpu, &fp));
			const float trustVal = 1.0f;
			pl_tex_params trp{};
			trp.w = 1; trp.h = 1; trp.format = f32Fmt; trp.sampleable = true; trp.initial_data = &trustVal;
			TexGuard trustTex(gpu, pl_tex_create(gpu, &trp));

			pl_frame srcFrame{};
			srcFrame.num_planes = 1;
			srcFrame.planes[0].texture = lumaTex.tex;
			srcFrame.planes[0].components = 1;
			srcFrame.planes[0].component_mapping[0] = 0;
			srcFrame.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
			srcFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			srcFrame.repr.levels = PL_COLOR_LEVELS_FULL;

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			Assert::IsTrue(ScalerKernels::ParseToken("lanczos3", cfg.sharpFilter));
			cfg.safeFilter = ScalerKernels::DilatedLanczos3AliasSafe();
			cfg.wBase = 0.5f;
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, sw, sh, sw * 2, sh * 2, false, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			auto runRoute = [&](float codedRatio, uint64_t seq) -> std::vector<float>
			{
				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				Route4k::Terms terms;
				terms.liveTermsRequested = true;
				terms.edgeTex = edgeTex.tex;
				terms.edgeIsStageEightBit = true;
				terms.p10gTex = p10gTex.tex;
				terms.field = fieldTex.tex;
				terms.frameTrust = trustTex.tex;
				terms.sequence = seq;
				terms.deliveredW = sw;
				terms.deliveredH = sh;
				terms.frameSeconds = 1.0f / 24.0f;
				terms.motionStrength = 1.0f;
				terms.physicsMotion = true;
				terms.shutterDuty = 0.5f;
				terms.codedRatioX = codedRatio;
				terms.codedRatioY = codedRatio;
				terms.quantStepCodes10 = 4.0f;
				terms.grainVarianceCodes10 = 2.0f;
				terms.focusW = bw; terms.focusH = bh;
				terms.focusRG16.assign(static_cast<size_t>(bw * bh * 2), 0u);

				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, rig.dispatch, srcFrame, plan, cfg, out, 0, terms), Wide(mod.LastError()).c_str());
				Assert::IsNotNull(mod.ActiveMotionMap());
				Assert::AreEqual(16, mod.ActiveMotionMap()->params.format->component_depth[0],
					L"Route4k MotionMap must allocate 16-bit float RGBA16F");
				std::vector<float> px;
				Assert::IsTrue(DownloadFloats(gpu, out.planes[0].texture, px));
				return px;
			};

			// T-03: Independent CPU 2-pass closed-form oracle (AcrossFirst) using ScalerKernels::Weight + physics-slack
			// antiringing clamp (replaces tautological ScalerPass self-oracle so F-04 Spec::blur dilation is genuinely verified).
			const float oracleSlack = HybridBlend::PhysicsAntiringSlack(2.0f / (1023.0f * 1023.0f), 4.0f / 1023.0f);
			auto cpuOrtho2Pass = [](const std::vector<float>& in, int inW, int inH, int outW, int outH,
				const ScalerKernels::Spec& spec, float antiring, float slack) -> std::vector<float>
			{
				const double ar = static_cast<double>(HybridBlend::SanitizeUnit(antiring));
				const double sl = static_cast<double>((std::max)(slack, 0.0f));
				std::vector<float> tmp(static_cast<size_t>(outW * inH), 0.0f);
				{
					const double scale = static_cast<double>(inW) / static_cast<double>(outW);
					const double fscale = (std::max)(1.0, scale);
					const double effR = ScalerKernels::Radius(spec) * fscale;
					for (int y = 0; y < inH; ++y)
						for (int x = 0; x < outW; ++x)
						{
							const double c = (static_cast<double>(x) + 0.5) * scale - 0.5;
							const int first = static_cast<int>(std::ceil(c - effR));
							const int last = static_cast<int>(std::floor(c + effR));
							const int k0 = static_cast<int>(std::floor(c));
							double acc = 0.0, wsum = 0.0, lo = 1e30, hi = -1e30;
							bool haveNear = false;
							for (int k = first; k <= last; ++k)
							{
								const double w = ScalerKernels::Weight(spec, (static_cast<double>(k) - c) / fscale);
								const int kc = (std::max)(0, (std::min)(inW - 1, k));
								const double v = static_cast<double>(in[static_cast<size_t>(y * inW + kc)]);
								acc += w * v;
								wsum += w;
								if (k == k0 || k == k0 + 1) { lo = (std::min)(lo, v); hi = (std::max)(hi, v); haveNear = true; }
							}
							if (std::fabs(wsum) > 1e-12) acc /= wsum;
							if (ar > 0.0 && haveNear)
							{
								const double clamped = (std::max)(lo - sl, (std::min)(hi + sl, acc));
								acc = acc + ar * (clamped - acc);
							}
							tmp[static_cast<size_t>(y * outW + x)] = static_cast<float>(acc);
						}
				}
				std::vector<float> out(static_cast<size_t>(outW * outH), 0.0f);
				{
					const double scale = static_cast<double>(inH) / static_cast<double>(outH);
					const double fscale = (std::max)(1.0, scale);
					const double effR = ScalerKernels::Radius(spec) * fscale;
					for (int y = 0; y < outH; ++y)
					{
						const double c = (static_cast<double>(y) + 0.5) * scale - 0.5;
						const int first = static_cast<int>(std::ceil(c - effR));
						const int last = static_cast<int>(std::floor(c + effR));
						const int k0 = static_cast<int>(std::floor(c));
						for (int x = 0; x < outW; ++x)
						{
							double acc = 0.0, wsum = 0.0, lo = 1e30, hi = -1e30;
							bool haveNear = false;
							for (int k = first; k <= last; ++k)
							{
								const double w = ScalerKernels::Weight(spec, (static_cast<double>(k) - c) / fscale);
								const int kc = (std::max)(0, (std::min)(inH - 1, k));
								const double v = static_cast<double>(tmp[static_cast<size_t>(kc * outW + x)]);
								acc += w * v;
								wsum += w;
								if (k == k0 || k == k0 + 1) { lo = (std::min)(lo, v); hi = (std::max)(hi, v); haveNear = true; }
							}
							if (std::fabs(wsum) > 1e-12) acc /= wsum;
							if (ar > 0.0 && haveNear)
							{
								const double clamped = (std::max)(lo - sl, (std::min)(hi + sl, acc));
								acc = acc + ar * (clamped - acc);
							}
							out[static_cast<size_t>(y * outW + x)] = static_cast<float>(acc);
						}
					}
				}
				return out;
			};
			const std::vector<float> safeRef = cpuOrtho2Pass(srcY, sw, sh, sw * 2, sh * 2, cfg.safeFilter, cfg.safeAntiring, oracleSlack);
			const std::vector<float> undilatedRef = cpuOrtho2Pass(srcY, sw, sh, sw * 2, sh * 2, cfg.sharpFilter, cfg.safeAntiring, oracleSlack);

			const std::vector<float> pxNative = runRoute(1.0f, 501u);
			const std::vector<float> pxAlreadyUpscaled = runRoute(0.30f, 502u); // rho=0.30 <= 1/R (1/3 for Lanczos3) -> SourceNyquistGate = 0 -> forces w = 0 (safe branch)!

			float errGatedVsSafe = 0.0f, diffNativeVsSafe = 0.0f, diffGatedVsUndilated = 0.0f;
			for (size_t i = 0; i < safeRef.size(); ++i)
			{
				errGatedVsSafe = (std::max)(errGatedVsSafe, std::fabs(pxAlreadyUpscaled[i] - safeRef[i]));
				diffNativeVsSafe = (std::max)(diffNativeVsSafe, std::fabs(pxNative[i] - safeRef[i]));
				diffGatedVsUndilated = (std::max)(diffGatedVsUndilated, std::fabs(pxAlreadyUpscaled[i] - undilatedRef[i]));
			}
			Assert::IsTrue(errGatedVsSafe <= 5e-4f,
				L"P14g SourceNyquistGate (codedRatio=0.30 <= 1/3 for Lanczos3) must match independent CPU DilatedLanczos3AliasSafe oracle");
			Assert::IsTrue(diffGatedVsUndilated > 5e-3f,
				L"T-03 negative control: DilatedLanczos3AliasSafe must diverge from undilated Lanczos3 (>5e-3)");
			Assert::IsTrue(diffNativeVsSafe > 5e-3f,
				L"Positive control: native Nyquist source (codedRatio=1.0) must engage sharp Lanczos branch (>5e-3 divergence from safe)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OddLetterboxTopLeftChromaClampExcludesBarTexel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OddLetterboxTopLeftChromaClampExcludesBarTexel)
		{
			// AUD04-G15: 2-plane 4:2:0 TOP_LEFT odd letterbox crop = {0, 15, 128, 113} must exclude
			// bar-sited cy = 7 (p = 14.0 < 15), contrasted against outward {0, 14, 128, 114} negative control.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"WARP device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 128, sh = 128, cw = 64, ch = 64;
			const int dw = 256, dh = 256;
			std::vector<uint16_t> yData(static_cast<size_t>(sw) * sh, 0u);
			for (int y = 15; y < 113; ++y)
				for (int x = 0; x < sw; ++x)
					yData[static_cast<size_t>(y) * sw + x] = static_cast<uint16_t>(std::lround(0.75 * 65535.0));

			std::vector<uint16_t> uvData(static_cast<size_t>(cw) * ch * 2u, 0u);
			for (int cy = 0; cy < ch; ++cy)
				for (int cx = 0; cx < cw; ++cx)
				{
					const bool active = (cy >= 8 && cy < 56);
					uvData[(static_cast<size_t>(cy) * cw + cx) * 2u + 0u] =
						static_cast<uint16_t>(std::lround((active ? 0.85 : 0.10) * 65535.0));
					uvData[(static_cast<size_t>(cy) * cw + cx) * 2u + 1u] =
						static_cast<uint16_t>(std::lround((active ? 0.15 : 0.90) * 65535.0));
				}

			pl_tex_params yp{};
			yp.w = sw; yp.h = sh; yp.format = pl_find_named_fmt(gpu, "r16"); yp.sampleable = true; yp.initial_data = yData.data();
			TexGuard yTex(gpu, pl_tex_create(gpu, &yp));
			pl_tex_params uvp{};
			uvp.w = cw; uvp.h = ch; uvp.format = pl_find_named_fmt(gpu, "rg16"); uvp.sampleable = true; uvp.initial_data = uvData.data();
			TexGuard uvTex(gpu, pl_tex_create(gpu, &uvp));
			Assert::IsTrue(yTex.tex && uvTex.tex);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.5f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, false, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			auto makeFrame = [&](float cropTop, float cropBot) {
				pl_frame f{};
				f.num_planes = 2;
				f.planes[0].texture = yTex.tex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.planes[1].texture = uvTex.tex; f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = PL_CHANNEL_CB; f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				f.planes[1].shift_x = -0.5f;
				f.planes[1].shift_y = -0.5f;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16;
				f.repr.bits.color_depth = 10;
				f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				f.crop = { 0.0f, cropTop, static_cast<float>(sw), cropBot };
				return f;
			};

			Route4k::Module mod;
			Route4kGuard modGuard(gpu, mod);

			pl_frame outOdd{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, makeFrame(15.0f, 113.0f), plan, cfg, outOdd, 0));
			std::vector<float> uvOdd;
			Assert::IsTrue(DownloadFloatComponents(gpu, outOdd.planes[1].texture, 2, uvOdd));
			const int outCW = outOdd.planes[1].texture->params.w;
			const size_t topActiveIdx = (static_cast<size_t>(16) * outCW + outCW / 2) * 2u;
			Assert::AreEqual(0.85f, uvOdd[topActiveIdx + 0u], 2e-3f,
				L"odd TOP_LEFT crop {0,15,128,113} must exclude bar-sited cy=7 and preserve Cb=0.85 at y=16");
			Assert::AreEqual(0.15f, uvOdd[topActiveIdx + 1u], 2e-3f,
				L"odd TOP_LEFT crop {0,15,128,113} must exclude bar-sited cy=7 and preserve Cr=0.15 at y=16");

			pl_frame outEvenBleed{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, makeFrame(14.0f, 114.0f), plan, cfg, outEvenBleed, 1));
			std::vector<float> uvBleed;
			Assert::IsTrue(DownloadFloatComponents(gpu, outEvenBleed.planes[1].texture, 2, uvBleed));
			Assert::IsTrue(std::fabs(uvBleed[topActiveIdx + 0u] - 0.85f) > 0.05f,
				L"negative control: outward {0,14,128,114} includes bar-sited cy=7 and contaminates y=16 Cb");
			Assert::IsTrue(std::fabs(uvBleed[topActiveIdx + 1u] - 0.15f) > 0.05f,
				L"negative control: outward {0,14,128,114} includes bar-sited cy=7 and contaminates y=16 Cr");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(StageEightBitEdgeScaleNormalizesFullLimitedAndLsbAligned10BitEncodings)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StageEightBitEdgeScaleNormalizesFullLimitedAndLsbAligned10BitEncodings)
		{
			// AUD04-G15: Verify terms.edgeIsStageEightBit = true SDR-gamma stageEdgeScale = 0.25 / stageSpan
			// parity across full-range 10-bit P010, studio-limited 10-bit P010, and LSB-aligned (bit_shift = 0)
			// 10-in-16 UNORM encodings.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"WARP device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 64, sh = 64, dw = 128, dh = 128;
			pl_fmt r16 = pl_find_named_fmt(gpu, "r16");
			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_LINEAR));
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(r16 && r32f && rgba32f);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 1.0f;
			cfg.sharpAntiring = 0.0f;
			cfg.safeAntiring = 0.0f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, false, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			// High-grain P10g map (N_b = 100 -> g = grainFloor = 0) so w == 0 when e == 0 (safeFilter)
			// and w == 1 when e == 1 (sharpFilter, because hb_weight overrides grain damping on strong edges!).
			std::vector<float> p10gData(static_cast<size_t>(sw / 16) * (sh / 16) * 4u, 100.0f);
			pl_tex_params gp{};
			gp.w = sw / 16; gp.h = sh / 16; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = p10gData.data();
			TexGuard p10gTex(gpu, pl_tex_create(gpu, &gp));
			Assert::IsNotNull(p10gTex.tex);

			struct EncodingCase
			{
				const char* name;
				bool limited;
				int bitShift;
			};
			const EncodingCase cases[3] = {
				{ "full-range 10-bit P010", false, 6 },
				{ "limited-range 10-bit P010", true, 6 },
				{ "LSB-aligned 10-in-16 (bit_shift=0)", true, 0 }
			};

			for (const EncodingCase& ec : cases)
			{
				const uint16_t shiftMul = static_cast<uint16_t>(1u << ec.bitShift);
				const double cu = static_cast<double>(shiftMul) / 65535.0;
				const double stageSpan = (ec.limited ? 876.0 : 1023.0) * cu;
				const int codeLo = ec.limited ? (64 + 180) : 200;
				const int codeHi = ec.limited ? (64 + 680) : 820;

				std::vector<uint16_t> y16(static_cast<size_t>(sw) * sh, 0u);
				for (int y = 0; y < sh; ++y)
					for (int x = 0; x < sw; ++x)
					{
						const int c10 = (((x / 2) + (y / 2)) & 1) ? codeHi : codeLo;
						y16[static_cast<size_t>(y) * sw + x] = static_cast<uint16_t>(c10 * shiftMul);
					}
				pl_tex_params yp{};
				yp.w = sw; yp.h = sh; yp.format = r16; yp.sampleable = true; yp.initial_data = y16.data();
				TexGuard srcTex(gpu, pl_tex_create(gpu, &yp));
				Assert::IsNotNull(srcTex.tex);

				ScalerPass::Module sharpRef, safeRef;
				ScalerGuard gSharp(gpu, sharpRef), gSafe(gpu, safeRef);
				ScalerPass::Settings st;
				st.filter = cfg.sharpFilter; st.axis = ScalerPass::Axis::Both;
				st.precision = ScalerPass::Precision::F32; st.order = ScalerPass::Order::AcrossFirst; st.antiring = 0.0f;
				const ScalerPass::Source sp = { srcTex.tex, 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };
				pl_tex sharpTex = nullptr, safeTex = nullptr;
				Assert::IsTrue(sharpRef.Apply(gpu, dev.dispatch, sp, dw, dh, st, sharpTex, 0));
				st.filter = cfg.safeFilter;
				Assert::IsTrue(safeRef.Apply(gpu, dev.dispatch, sp, dw, dh, st, safeTex, 0));
				std::vector<float> sharpPx, safePx;
				Assert::IsTrue(DownloadFloats(gpu, sharpTex, sharpPx));
				Assert::IsTrue(DownloadFloats(gpu, safeTex, safePx));

				float refSep = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
						refSep = (std::max)(refSep, std::fabs(sharpPx[static_cast<size_t>(y) * dw + x] - safePx[static_cast<size_t>(y) * dw + x]));
				Assert::IsTrue(refSep > 2e-4f, L"sharp vs safe reference outputs must diverge");

				pl_frame frame{};
				frame.num_planes = 1;
				frame.planes[0].texture = srcTex.tex;
				frame.planes[0].components = 1;
				frame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				frame.repr.sys = PL_COLOR_SYSTEM_BT_709;
				frame.repr.levels = ec.limited ? PL_COLOR_LEVELS_LIMITED : PL_COLOR_LEVELS_FULL;
				frame.repr.bits.sample_depth = 16;
				frame.repr.bits.color_depth = 10;
				frame.repr.bits.bit_shift = ec.bitShift;
				frame.color = pl_color_space_bt709;
				frame.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

				// Stage 8-bit Sobel |G| = 4 * logicalGrad8 * stageSpan (mild = 5.0 < edgeLo=8; strong = 60.0 > edgeHi=40).
				const float mildStageVal = static_cast<float>(4.0 * 5.0 * stageSpan);
				const float strongStageVal = static_cast<float>(4.0 * 60.0 * stageSpan);
				std::vector<float> mildEdge(static_cast<size_t>(sw) * sh, mildStageVal);
				std::vector<float> strongEdge(static_cast<size_t>(sw) * sh, strongStageVal);
				pl_tex_params ep{};
				ep.w = sw; ep.h = sh; ep.format = r32f; ep.sampleable = true;
				ep.initial_data = mildEdge.data();
				TexGuard mildEdgeTex(gpu, pl_tex_create(gpu, &ep));
				ep.initial_data = strongEdge.data();
				TexGuard strongEdgeTex(gpu, pl_tex_create(gpu, &ep));
				Assert::IsTrue(mildEdgeTex.tex && strongEdgeTex.tex);

				Route4k::Terms terms;
				terms.liveTermsRequested = true;
				terms.edgeIsStageEightBit = true;
				terms.p10gTex = p10gTex.tex;
				terms.grainFloor = 0.0f;
				terms.p10gCodeToEightBit = 255.0f / 1023.0f;
				terms.p10gBlockPx = 16;

				Route4k::Module mod;
				Route4kGuard modGuard(gpu, mod);

				terms.edgeTex = mildEdgeTex.tex;
				pl_frame outMild{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, frame, plan, cfg, outMild, 0, terms));
				std::vector<float> mildPx;
				Assert::IsTrue(DownloadFloats(gpu, outMild.planes[0].texture, mildPx));

				terms.edgeTex = strongEdgeTex.tex;
				pl_frame outStrong{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, frame, plan, cfg, outStrong, 1, terms));
				std::vector<float> strongPx;
				Assert::IsTrue(DownloadFloats(gpu, outStrong.planes[0].texture, strongPx));

				float errMildVsSafe = 0.0f, errStrongVsSharp = 0.0f;
				for (int y = 8; y < dh - 8; ++y)
					for (int x = 8; x < dw - 8; ++x)
					{
						const size_t i = static_cast<size_t>(y) * dw + x;
						errMildVsSafe = (std::max)(errMildVsSafe, std::fabs(mildPx[i] - safePx[i]));
						errStrongVsSharp = (std::max)(errStrongVsSharp, std::fabs(strongPx[i] - sharpPx[i]));
					}
				const float tol = static_cast<float>(2e-4 * stageSpan + 1e-6);
				Assert::IsTrue(errMildVsSafe <= tol,
					(L"F-14 stageEdgeScale mild contrast must hold e==0 (safeFilter) for " + Wide(ec.name)).c_str());
				Assert::IsTrue(errStrongVsSharp <= tol,
					(L"F-14 stageEdgeScale strong edge must saturate e==1 (sharpFilter) for " + Wide(ec.name)).c_str());

				if (ec.bitShift == 0)
				{
					// Negative control on LSB-aligned {16,10,0}: PQ transfer forces stageEdgeScale = 0.25f (un-normalized),
					// shrinking grad 60 -> ~0.8 < edgeLo=8 and collapsing the strong edge back to safeFilter!
					pl_frame pqFrame = frame;
					pqFrame.color.transfer = PL_COLOR_TRC_PQ;
					pl_frame outUnscaled{};
					Assert::IsTrue(mod.Apply(gpu, dev.dispatch, pqFrame, plan, cfg, outUnscaled, 2, terms));
					std::vector<float> unscaledPx;
					Assert::IsTrue(DownloadFloats(gpu, outUnscaled.planes[0].texture, unscaledPx));
					float diffUnscaledVsSharp = 0.0f;
					for (int y = 8; y < dh - 8; ++y)
						for (int x = 8; x < dw - 8; ++x)
						{
							const size_t i = static_cast<size_t>(y) * dw + x;
							diffUnscaledVsSharp = (std::max)(diffUnscaledVsSharp, std::fabs(unscaledPx[i] - sharpPx[i]));
						}
					Assert::IsTrue(diffUnscaledVsSharp > refSep * 0.5f,
						L"negative control: without 0.25/stageSpan normalization, LSB-aligned {16,10,0} collapses strong edge");
				}
			}
		}
	};
}
