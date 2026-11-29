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
#include <VP-V/core/SlotContracts.h>
#include <VP-V/core/SlotRegistry.h>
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
#include <limits>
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

	// Audit 2026-11-28 H7 (WAIVER-SCALER-FIX-H7): the route's blend reads LIVE per-pixel terms; the GPU tests hand it a constant
	// edge map (e = 1: a clean edge, so the edge-grain term is 1 and w = w_base x b exactly) and a constant grain level, so the
	// former static-weight expectations (w = w_base) hold through the live law; with no edge map the route takes the sharp
	// branch alone (N1.4).
	struct LiveTermsFixture
	{
		pl_gpu gpu = nullptr;
		pl_tex edge = nullptr, grain = nullptr;
		Route4k::Terms terms;
		LiveTermsFixture(pl_gpu g, int deliveredW, int deliveredH, int inputW, int inputH, double edgeGrad8 = 200.0, double nb = 0.0) : gpu(g)
		{
			pl_fmt r32f = pl_find_named_fmt(gpu, "r32f"), rgba32f = pl_find_named_fmt(gpu, "rgba32f");
			const double scale = 0.25 * (255.0 / 1023.0) * std::sqrt((static_cast<double>(deliveredW) / inputW) * (static_cast<double>(deliveredH) / inputH));
			std::vector<float> e(static_cast<size_t>(deliveredW) * deliveredH, static_cast<float>(edgeGrad8 / scale));
			pl_tex_params ep{};
			ep.w = deliveredW; ep.h = deliveredH; ep.format = r32f; ep.sampleable = true; ep.initial_data = e.data();
			edge = pl_tex_create(gpu, &ep);
			const int bw = (deliveredW + 15) / 16, bh = (deliveredH + 15) / 16;
			std::vector<float> gl(static_cast<size_t>(bw) * bh * 4, 0.0f);
			for (size_t i = 0; i < gl.size(); i += 4) gl[i] = static_cast<float>(nb);
			pl_tex_params gp{};
			gp.w = bw; gp.h = bh; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = gl.data();
			grain = pl_tex_create(gpu, &gp);
			terms.edgeMap = edge;
			terms.grainLevel = grain;
			terms.deliveredW = deliveredW;
			terms.deliveredH = deliveredH;
		}
		~LiveTermsFixture()
		{
			if (edge) pl_tex_destroy(gpu, &edge);
			if (grain) pl_tex_destroy(gpu, &grain);
		}
		LiveTermsFixture(const LiveTermsFixture&) = delete;
		LiveTermsFixture& operator=(const LiveTermsFixture&) = delete;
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
			// Audit 2026-11-28 H2 (WAIVER-SCALER-FIX-H2): the omitted comparison - coded-grid chroma before the route.
			const PipelineSlots::Info& chroma = PipelineSlots::Get(PipelineSlots::Id::ScalingChromaUpscale);
			Assert::IsTrue(chroma.order < route.order && chroma.order > restore.order,
				L"scaling.chroma_upscale (coded grid) must run after the repairs and before scaling.route_4k");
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
			LiveTermsFixture live(gpu, dw, dh, sw, sh, 20.0, 9.0);   // a partial edge and grain reading: a real blend
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, srcFrame, plan, cfg, outFrame, 0, live.terms),
				Wide("Route4k::Apply failed: " + mod.LastError()).c_str());
			Assert::AreEqual(0ull, mod.Failures());
			// Audit H7: every term live -> the blend ran with them and no fallback is engaged (the static-weight entry is gone).
			Assert::IsTrue(!mod.Fallback().engaged && mod.LastTerms().edge && mod.LastTerms().grain,
				Wide("live terms: no fallback, got: " + mod.Fallback().reason).c_str());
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
			LiveTermsFixture live(gpu, dw, dh, sw, sh);   // e = 1: w = w_base exactly
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, live.terms),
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
			// Audit 2026-11-28 H2 (WAIVER-SCALER-FIX-H2): the route's chroma is Catmull-Rom (the N6 standard), never the sharp branch.
			ScalerPass::Settings cSt;
			cSt.filter = Route4k::ChromaFilter();
			cSt.axis = ScalerPass::Axis::Both;
			cSt.plane = ScalerPass::Plane::Chroma;
			cSt.precision = ScalerPass::Precision::F32;
			cSt.order = ScalerPass::Order::AcrossFirst;
			cSt.antiring = 0.0f;
			pl_tex chromaRefOut = nullptr;
			Assert::IsTrue(chromaRef.Apply(gpu, dev.dispatch, cSrc, dcw, dch, cSt, chromaRefOut, 0));

			ScalerPass::Settings cWrongSt = cSt;
			cWrongSt.filter = cfg.sharpFilter;   // the pre-fix route chroma (Lanczos-3 on the subsampled grid)
			cWrongSt.antiring = cfg.sharpAntiring;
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
				(L"negative control: the Lanczos-3 chroma (pre-fix) must differ from the Catmull-Rom plane 1 output, maxDiff=" + std::to_wstring(maxChromaNegDiff)).c_str());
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
			LiveTermsFixture live(gpu, dw, dh, sw, sh);   // e = 1: w = w_base exactly (WAIVER-SCALER-FIX-H7)
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, cfg, out, 0, live.terms),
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

		// Audit 2026-11-28 H7 (WAIVER-SCALER-FIX-H7): the route's blend reads the LIVE per-pixel terms (kEdgeMap, kP10gGrainLevel,
		// the bitrate term) through hb_weight, the same law as the end placement; no edge map = the sharp branch alone (N1.4,
		// visible). Replaces POD2-M8's static e/g/m test (static terms no longer exist).
		BEGIN_TEST_METHOD_ATTRIBUTE(LiveEdgeGrainBitrateTermsDriveTheRouteBlend)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveEdgeGrainBitrateTermsDriveTheRouteBlend)
		{
			Route4k::Config defaultCfg;
			Assert::AreEqual(1.0f, defaultCfg.wBase, 1e-6f, L"the route's w_base default is adaptive_upscale_w_base's (1.0)");

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int sw = 32, sh = 32, dw = 64, dh = 64;
			std::vector<float> srcPx(static_cast<size_t>(sw) * sh, 0.25f);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					srcPx[static_cast<size_t>(y) * sw + x] = ((x / 2 + y / 2) & 1) ? 0.85f : 0.15f;

			pl_fmt r32f = pl_find_named_fmt(gpu, "r32f");
			pl_fmt rgba32f = pl_find_named_fmt(gpu, "rgba32f");
			Assert::IsNotNull(r32f);
			Assert::IsNotNull(rgba32f);
			pl_tex_params sp{};
			sp.w = sw; sp.h = sh; sp.format = r32f; sp.sampleable = true; sp.initial_data = srcPx.data();
			TexGuard srcTex(gpu, pl_tex_create(gpu, &sp));
			Assert::IsNotNull(srcTex.tex);

			// The edge map at the delivered raster (dw x dh), constant: grad = 0.25 x G x 255/1023 x sqrt(dw/sw x dh/sh) = 24
			// (8-bit codes) -> e = smoothstep(8, 40, 24) = 0.5.
			const double gradScale = 0.25 * (255.0 / 1023.0) * std::sqrt((static_cast<double>(dw) / sw) * (static_cast<double>(dh) / sh));
			const float edgeG = static_cast<float>(24.0 / gradScale);
			std::vector<float> edgePx(static_cast<size_t>(dw) * dh, edgeG);
			pl_tex_params ep{};
			ep.w = dw; ep.h = dh; ep.format = r32f; ep.sampleable = true; ep.initial_data = edgePx.data();
			TexGuard edgeTex(gpu, pl_tex_create(gpu, &ep));
			Assert::IsNotNull(edgeTex.tex);
			// The grain level per 16 x 16 delivered block, constant N: energy = sqrt(N) x 3.5682 x 255/1023 = 5 ->
			// g = mix(0.4, 1, 1 - smoothstep(2, 8, 5)) = 0.7.
			const double nb = std::pow(5.0 / static_cast<double>(AdaptiveDownscale::GrainLevelEnergyScale(255.0f / 1023.0f)), 2.0);
			std::vector<float> grainPx(static_cast<size_t>(dw / 16) * (dh / 16) * 4, 0.0f);
			for (size_t i = 0; i < grainPx.size(); i += 4) grainPx[i] = static_cast<float>(nb);
			pl_tex_params gp{};
			gp.w = dw / 16; gp.h = dh / 16; gp.format = rgba32f; gp.sampleable = true; gp.initial_data = grainPx.data();
			TexGuard grainTex(gpu, pl_tex_create(gpu, &gp));
			Assert::IsNotNull(grainTex.tex);

			pl_frame srcFrame{};
			srcFrame.num_planes = 1;
			srcFrame.planes[0].texture = srcTex.tex;
			srcFrame.planes[0].components = 1;
			srcFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			srcFrame.crop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			auto runWith = [&](const Route4k::Config& c, const Route4k::Terms& t, std::string& outStatus, std::string& outNote) -> std::vector<float>
			{
				const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, c);
				Assert::IsTrue(plan.shouldRun);
				Route4k::Module mod;
				Route4kGuard guard(gpu, mod);
				pl_frame outF{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, srcFrame, plan, c, outF, 0, t),
					Wide("Route4k::Apply failed: " + mod.LastError()).c_str());
				outStatus = mod.Status();
				outNote = mod.TermNote();
				std::vector<float> got;
				Assert::IsTrue(DownloadFloats(gpu, outF.planes[0].texture, got));
				return got;
			};
			Route4k::Terms live;
			live.edgeMap = edgeTex.tex;
			live.grainLevel = grainTex.tex;
			live.deliveredW = dw;
			live.deliveredH = dh;
			live.bitrate = 0.9f;

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.8f;
			std::string sharpStatus, sharpNote, safeStatus, safeNote, status, note;
			// No edge map: the sharp branch alone, visibly (N1.4).
			const std::vector<float> sharpOut = runWith(cfg, Route4k::Terms(), sharpStatus, sharpNote);
			Assert::IsTrue(sharpNote.find("no edge map: sharp branch alone") != std::string::npos,
				(L"no edge map is visible, got: " + Wide(sharpNote)).c_str());
			Route4k::Config safeCfg = cfg;
			safeCfg.wBase = 0.0f;
			const std::vector<float> safeOut = runWith(safeCfg, live, safeStatus, safeNote);
			const std::vector<float> out = runWith(cfg, live, status, note);
			Assert::IsTrue(status.find("terms e+ g+") != std::string::npos, (L"status names the live terms, got: " + Wide(status)).c_str());
			Assert::IsTrue(note.empty(), (L"no term fallback with every product live, got: " + Wide(note)).c_str());

			HybridBlend::Terms t;
			t.wBase = cfg.wBase;
			t.edge = 0.5f;
			t.grain = 0.7f;
			t.motion = 1.0f;
			t.bitrate = live.bitrate;
			const float expectedW = HybridBlend::Weight(t);   // 0.8 x 0.9 x (1 - 0.5 x 0.3) = 0.612
			Assert::AreEqual(0.612f, expectedW, 1e-5f, L"the CPU law of this case");
			float maxErr = 0.0f, maxVsSharp = 0.0f;
			for (size_t i = 0; i < out.size(); ++i)
			{
				const float want = HybridBlend::BlendLuma(sharpOut[i], safeOut[i], expectedW);
				maxErr = (std::max)(maxErr, std::fabs(out[i] - want));
				maxVsSharp = (std::max)(maxVsSharp, std::fabs(out[i] - sharpOut[i]));
			}
			// H7 (waiver check 11-29): the original 1e-5 again (the route textures are float32; w from the constructed terms is exact
			// to ~1e-6, so the blend's per-pixel error is ~1e-6 x |safe - sharp|); the measured value is logged for the record.
			Logger::WriteMessage((L"route live-terms maxErr " + std::to_wstring(maxErr) + L"\n").c_str());
			Assert::IsTrue(maxErr <= 1e-5f,
				(L"GPU route blend must match HybridBlend::Weight(w_base, e, g, m, b) per pixel, maxErr=" + std::to_wstring(maxErr)).c_str());
			Assert::IsTrue(maxVsSharp > 0.02f, L"negative control: the live terms move the output away from the sharp branch");
			// Polarity (H4): a clean edge (e = 1) lifts the grain lean: w = w_base x b exactly.
			std::vector<float> strongEdge(static_cast<size_t>(dw) * dh, static_cast<float>(200.0 / gradScale));
			pl_tex_params sp2 = ep; sp2.initial_data = strongEdge.data();
			TexGuard strongTex(gpu, pl_tex_create(gpu, &sp2));
			Route4k::Terms edgeTerms = live;
			edgeTerms.edgeMap = strongTex.tex;
			const std::vector<float> edgeOut = runWith(cfg, edgeTerms, status, note);
			const float wEdge = cfg.wBase * live.bitrate;
			float maxEdgeErr = 0.0f;
			for (size_t i = 0; i < edgeOut.size(); ++i)
				maxEdgeErr = (std::max)(maxEdgeErr, std::fabs(edgeOut[i] - HybridBlend::BlendLuma(sharpOut[i], safeOut[i], wEdge)));
			Logger::WriteMessage((L"route clean-edge maxErr " + std::to_wstring(maxEdgeErr) + L"
").c_str());
			Assert::IsTrue(maxEdgeErr <= 1e-5f,   // the same derivation as the live-terms case above
				(L"H4: a clean edge leans sharp (grain lean lifted), maxErr=" + std::to_wstring(maxEdgeErr)).c_str());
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
				// Audit 2026-11-28 L2: the clamp feeds the samplers only - the output's bars are the input's bars (black), never the
				// edge-replicated picture (0.90) the clamp texture holds there (red on d01f67e84).
				float maxBarY = 0.0f;
				for (int y = 0; y < dh; ++y)
				{
					if (y >= 16 && y < 80) continue;
					for (int x = 0; x < dw; ++x)
						maxBarY = (std::max)(maxBarY, std::fabs(gotY[static_cast<size_t>(y) * dw + x]));
				}
				Assert::IsTrue(maxBarY <= 1e-6f, (L"L2: luma bars stay the input's black, maxBar=" + std::to_wstring(maxBarY)).c_str());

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

		// S3-H2 (2) + audit 2026-11-28 M6 (WAIVER-SCALER-FIX-M6; doc 115 C32 "one-axis upscale: faithful 1-D only"): a one-axis
		// GPU upscale (H-only 64x96 -> 128x96 and V-only 128x48 -> 128x96) runs the faithful 1-D SHARP kernel with its
		// anti-ringing (it ran the softest kernel, hermite, on the only axis being scaled), engages no fallback, and preserves
		// 1-px Nyquist stripes on the 1:1 axis untouched.
		BEGIN_TEST_METHOD_ATTRIBUTE(OneAxisGpuUpscaleUsesFaithfulSharpKernelReleasesFallbackAndPreservesNyquist)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OneAxisGpuUpscaleUsesFaithfulSharpKernelReleasesFallbackAndPreservesNyquist)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();
			pl_fmt r32f = pl_find_named_fmt(gpu, "r32f");
			Assert::IsNotNull(r32f);

			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.75f;   // any w_base: one axis is the faithful 1-D form, never the blend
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
				Assert::IsTrue(mod.Status().find("(one-axis faithful 1-D;") != std::string::npos,
					Wide("one-axis Status() must report the faithful 1-D form: " + mod.Status()).c_str());
				Assert::IsFalse(mod.Fallback().engaged, L"one-axis upscale engages no fallback");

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
				Assert::IsTrue(mod.Status().find("(one-axis faithful 1-D;") != std::string::npos);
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
				// Audit H7 (WAIVER-SCALER-FIX-H7): no edge map handed in -> the sharp branch alone, visibly (N1.4).
				Assert::IsTrue(mod.Fallback().engaged && mod.Fallback().reason.find("no edge map: sharp branch alone") != std::string::npos,
					Wide("no edge map is a visible fallback: " + mod.Fallback().reason).c_str());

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
				LiveTermsFixture live(gpu, dw, dh, sw, sh, 20.0, 9.0);
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, f16Cfg, outF16, 0, live.terms),
					Wide("F16 Route4k::Apply failed: " + mod.LastError()).c_str());
				Assert::AreEqual(16, outF16.planes[0].texture->params.format->component_depth[0]);
				Assert::IsTrue(mod.FormatNote().find("route_4k blend: half float (f16 requested)") != std::string::npos,
					Wide("expected F16 FormatNote(), got: " + mod.FormatNote()).c_str());
				Assert::IsFalse(mod.Fallback().engaged, L"every term live: no fallback");

				// The same frame without the products: the term fallbacks engage visibly, and release when they return.
				pl_frame outNoTerms{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, f16Cfg, outNoTerms, 1));
				Assert::IsTrue(mod.Fallback().engaged, L"no edge map / grain level: a visible term fallback");
				pl_frame outAgain{};
				Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src, plan, f16Cfg, outAgain, 1, live.terms));
				Assert::IsFalse(mod.Fallback().engaged, L"the term fallback releases when the products return");
			}
		}
	};

	// Audit 2026-11-28 fixes (opus scaler fixer): CPU proofs of the one blend law, the grain domain, the branch roles, the
	// processing target, the chain order and the chroma siting bound. Each test fails on gemini/w5-union d01f67e84 (red) and
	// passes on r2/fix-scaler (green); see C:\dev\gemini-handoff\reviews\2026-11-28_scaler-FIX-log.md.
	TEST_CLASS(ScalerAuditFixCpuTests)
	{
	public:
		// H4: the edge term lifts the GRAIN lean on a clean edge (sharp), never the motion or the bitrate lean; off edges the
		// grain term alone. A mutation back to the downscale polarity (edge_term = 1 - e) fails every line here.
		BEGIN_TEST_METHOD_ATTRIBUTE(EdgesLeanSharpGrainMotionBitrateLeanSafe)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EdgesLeanSharpGrainMotionBitrateLeanSafe)
		{
			HybridBlend::Terms t;
			t.wBase = 1.0f; t.grain = 0.4f; t.motion = 1.0f; t.bitrate = 1.0f;
			t.edge = 1.0f;
			Assert::AreEqual(1.0f, HybridBlend::Weight(t), 1e-6f, L"a clean edge leans fully sharp whatever the grain reading");
			t.edge = 0.0f;
			Assert::AreEqual(0.4f, HybridBlend::Weight(t), 1e-6f, L"off edges the grain term alone");
			t.edge = 0.5f;
			Assert::AreEqual(0.7f, HybridBlend::Weight(t), 1e-6f, L"eg = 1 - (1 - e)(1 - g)");
			t.edge = 1.0f; t.motion = 0.25f;
			Assert::AreEqual(0.25f, HybridBlend::Weight(t), 1e-6f, L"the motion lean is NOT lifted on edges (pans shimmer on edges)");
			t.motion = 1.0f; t.bitrate = 0.5f;
			Assert::AreEqual(0.5f, HybridBlend::Weight(t), 1e-6f, L"the bitrate lean is NOT lifted on edges (coded noise rings on edges)");
			// Clean still detail (no grain, no motion, clean bitrate) leans sharp at any edge reading.
			t.bitrate = 1.0f; t.grain = 1.0f;
			for (float e : { 0.0f, 0.3f, 1.0f })
			{
				t.edge = e;
				Assert::AreEqual(1.0f, HybridBlend::Weight(t), 1e-6f, L"clean still detail leans sharp");
			}
			// Fail safe: non-finite inputs give the alias-safe lean.
			t.edge = std::numeric_limits<float>::quiet_NaN(); t.grain = std::numeric_limits<float>::quiet_NaN();
			Assert::AreEqual(0.0f, HybridBlend::Weight(t), 1e-6f, L"NaN edge and grain fail safe (alias-safe)");
			// The GLSL law is the same expression (5 terms, the edge-grain form): its text names both.
			const std::string glsl = HybridBlend::WeightGlsl();
			Assert::IsTrue(glsl.find("float hb_weight(float w_base, float e, float g, float m, float b)") != std::string::npos);
			Assert::IsTrue(glsl.find("1.0 - (1.0 - hb_unit(e)) * (1.0 - hb_unit(g))") != std::string::npos);
			// Waiver check 11-29 U25: ONE edge-ramp law for both placements (HybridBlend::EdgeTermGlsl / EdgeTerm), defined for
			// lo >= hi (a step at hi) where the GLSL built-in smoothstep is undefined.
			Assert::AreEqual(0.0f, HybridBlend::EdgeTerm(8.0f, 8.0f, 40.0f), 1e-7f);
			Assert::AreEqual(0.5f, HybridBlend::EdgeTerm(24.0f, 8.0f, 40.0f), 1e-7f, L"smoothstep midpoint");
			Assert::AreEqual(1.0f, HybridBlend::EdgeTerm(40.0f, 8.0f, 40.0f), 1e-7f);
			Assert::AreEqual(0.0f, HybridBlend::EdgeTerm(9.0f, 10.0f, 10.0f), 0.0f, L"lo == hi: a step at hi (below)");
			Assert::AreEqual(1.0f, HybridBlend::EdgeTerm(10.0f, 10.0f, 10.0f), 0.0f, L"lo == hi: a step at hi (at)");
			const std::string edgeGlsl = HybridBlend::EdgeTermGlsl();
			Assert::IsTrue(edgeGlsl.find("(lo < hi) ? smoothstep(lo, hi, grad) : step(hi, grad)") != std::string::npos);
		}

		// H1: the grain measure is converted from source codes to the thresholds' reference domain, never refused: slope 1 for
		// source-code pictures (unchanged), ~1 for a linear-hooked gamma-2.2 source, the transfer's own slope for BT.1886 and PQ.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainDomainSlopeConvertsLinearAndPqInsteadOfRefusing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainDomainSlopeConvertsLinearAndPqInsteadOfRefusing)
		{
			AdaptiveDownscale::GuardTransferParams g22;   // power 2.2, a = 1
			for (double c : { 0.05, 0.2, 0.5, 0.9 })
			{
				Assert::AreEqual(1.0f, AdaptiveDownscale::GrainDomainSlope(0.0f, g22, c), 0.0f, L"mode 0: slope exactly 1 (byte-identical)");
				const double y = AdaptiveDownscale::GuardLinear(g22, c);   // the linear-hooked luma of source code c
				Assert::AreEqual(1.0f, AdaptiveDownscale::GrainDomainSlope(1.0f, g22, y), 2e-3f, L"linear-hooked 2.2 source: slope ~1");
			}
			AdaptiveDownscale::GuardTransferParams bt1886;
			bt1886.g = 2.4f;
			const float sDark = AdaptiveDownscale::GrainDomainSlope(1.0f, bt1886, AdaptiveDownscale::GuardLinear(bt1886, 0.1));
			const float sBright = AdaptiveDownscale::GrainDomainSlope(1.0f, bt1886, AdaptiveDownscale::GuardLinear(bt1886, 0.9));
			Assert::IsTrue(std::fabs(sDark - sBright) > 0.05f, L"BT.1886: the slope follows the level (not a constant)");
			AdaptiveDownscale::GuardTransferParams pq;
			pq.mode = 1.0f;
			float lo = 1e9f, hi = -1e9f;
			for (double c : { 0.1, 0.3, 0.5, 0.58, 0.75 })
			{
				const float s = AdaptiveDownscale::GrainDomainSlope(2.0f, pq, c);
				Assert::IsTrue(std::isfinite(s) && s >= HybridBlend::kGrainSlopeMin && s <= HybridBlend::kGrainSlopeMax,
					L"PQ: finite, bounded slope");
				lo = (std::min)(lo, s); hi = (std::max)(hi, s);
			}
			Assert::IsTrue(hi - lo > 0.1f, L"PQ: the slope varies with the code (a per-pixel conversion, not a refusal)");
			// Physics check at SDR white in PQ (c = 0.58 ~ 203 nits): one PQ code there is about how many 2.2-reference codes?
			const double c = 0.58, h = 1e-4;
			auto refCode = [](double y) { return std::pow(y > 0.0 ? y : 0.0, 1.0 / 2.2); };
			const double num = (refCode(AdaptiveDownscale::GuardLinear(pq, c + h)) - refCode(AdaptiveDownscale::GuardLinear(pq, c - h))) / (2.0 * h);
			Assert::AreEqual(static_cast<float>(num), AdaptiveDownscale::GrainDomainSlope(2.0f, pq, c), 1e-2f, L"CPU slope = the derivative");
		}

		// B1 / M4: one parser, each branch from its role's list; Mitchell is in the table; legacy duplicates are refused.
		BEGIN_TEST_METHOD_ATTRIBUTE(BranchTokensFollowTheirRoles)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BranchTokensFollowTheirRoles)
		{
			ScalerKernels::Spec s;
			for (const char* sharp : { "lanczos2", "lanczos3", "lanczos4", "ewa_lanczossharp" })
			{
				Assert::IsTrue(ScalerKernels::ParseToken(sharp, s), L"sharp token parses");
				Assert::IsFalse(ScalerKernels::IsAliasSafeKind(s), L"a sharp kernel is not alias-safe");
			}
			for (const char* safe : { "catmull_rom", "mitchell", "hermite", " Hermite " })
			{
				Assert::IsTrue(ScalerKernels::ParseToken(safe, s), L"safe token parses");
				Assert::IsTrue(ScalerKernels::IsAliasSafeKind(s), L"an alias-safe kernel");
			}
			Assert::IsTrue(ScalerKernels::ParseToken("mitchell", s) && s.kind == ScalerKernels::Kind::Bicubic &&
				std::fabs(s.B - 1.0 / 3.0) < 1e-12 && std::fabs(s.C - 1.0 / 3.0) < 1e-12, L"Mitchell = bicubic B = C = 1/3");
			Assert::IsTrue(ScalerKernels::ParseToken("catmull_rom", s) && s.kind == ScalerKernels::Kind::CatmullRom);
			Assert::IsFalse(ScalerKernels::ParseToken("bicubic", s), L"the legacy duplicate 'bicubic' (= Catmull-Rom) is gone");
			Assert::IsTrue(ScalerKernels::Find("mitchell") >= 0, L"Mitchell is a table entry");
			// KernelInverse's candidates keep their order (Mitchell appended after them).
			Assert::IsFalse(ScalerKernels::Table()[static_cast<size_t>(ScalerKernels::Find("mitchell"))].inKernelInverse);
			Route4k::Config dc;
			Assert::IsTrue(ScalerKernels::IsAliasSafeKind(dc.safeFilter) && !ScalerKernels::IsAliasSafeKind(dc.sharpFilter));
			Assert::IsTrue(ScalerKernels::IsAliasSafeKind(AdaptiveDownscale::DefaultAliasSafeFilter()),
				L"the end placement's default alias-safe branch is soft (catmull_rom), not the polar faithful branch");
			Assert::IsTrue(Route4k::ChromaFilter().kind == ScalerKernels::Kind::CatmullRom, L"H2: route chroma = Catmull-Rom");
		}

		// Opus review 2026-11-29 H-1 (W6 entrance-ahead paths, EntranceSegment.cpp Route4k / GatherRoute4kTerms): the route's
		// edge / grain / motion terms are the PICTURE's. Frame N draws A = N and processes B = N + 1 ahead; the stateless B run
		// carries A's run.sequence. The terms of N and N + 1 differ, so the route must key them by the picture: B uses N + 1's,
		// A keeps N's, an interleaved A / B / A never re-gathers, and only the drawn frame advances the vector-validity history.
		// Before the fix one entry was keyed by run.sequence (the stateless B reused A's terms) and ProcessBAsA acquired N + 1
		// from N's memo; these seams did not exist, so the red is a mutation run (C2 log): TermsPictureSequence returning
		// runSequence, a one-entry cache, or an ahead picture advancing the history each turn this red.
		BEGIN_TEST_METHOD_ATTRIBUTE(RouteTermsBelongToThePictureOnTheAheadPaths)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RouteTermsBelongToThePictureOnTheAheadPaths)
		{
			const uint64_t N = 40;
			// The stateless B (ComputeProcessedB: run.sequence = A's N, the picture is N + 1) and the main paths.
			Assert::AreEqual(N + 1, Route4k::TermsPictureSequence(N, N + 1), L"stateless B: the route's picture is B (N + 1), not A");
			Assert::AreEqual(N, Route4k::TermsPictureSequence(N, 0), L"no override: the run's own frame");
			Assert::AreEqual(N + 1, Route4k::TermsPictureSequence(N + 1, 0), L"ProcessBAsA: run.sequence is B's own frame");

			// Per-picture terms: A (N) gathered, then B (N + 1) gathered into the OTHER entry, then A again hits N's entry.
			Route4k::TermsCache cache;
			bool gather = false;
			const int eA = Route4k::TermsEntryFor(cache, N, gather);
			Assert::IsTrue(gather, L"A's terms gathered once");
			const int eB = Route4k::TermsEntryFor(cache, N + 1, gather);
			Assert::IsTrue(gather, L"B's terms are its own gather (N + 1's products), never A's cached terms");
			Assert::AreNotEqual(eA, eB, L"A and B keep separate entries");
			Assert::AreEqual(eA, Route4k::TermsEntryFor(cache, N, gather), L"A again: N's entry");
			Assert::IsFalse(gather, L"an extra / crossfade re-render of A reuses N's terms (no re-gather)");
			Assert::AreEqual(eB, Route4k::TermsEntryFor(cache, N + 1, gather), L"B again: N + 1's entry");
			Assert::IsFalse(gather);
			// Next draw: A = N + 1 (B's own entry), B = N + 2 replaces the oldest (N).
			Assert::AreEqual(eB, Route4k::TermsEntryFor(cache, N + 1, gather));
			Assert::IsFalse(gather, L"the next draw's A is the previous ahead B: its terms already belong to it");
			Assert::AreEqual(eA, Route4k::TermsEntryFor(cache, N + 2, gather), L"the oldest entry (N) is the one replaced");
			Assert::IsTrue(gather);
			Route4k::TermsEntryFor(cache, 0, gather);
			Assert::IsTrue(gather, L"sequence 0 (unknown) always gathers");
			cache.Clear();
			Route4k::TermsEntryFor(cache, N, gather);
			Assert::IsTrue(gather, L"Clear (GPU release) drops every cached picture");

			// Vector validity: the drawn frame advances the history; the ahead B reads the drawn frame's chain, never advances it.
			bool haveLast = true;
			uint64_t last = N - 1;
			Assert::IsNull(Route4k::TermsMotionVerdict(true, true, true, N, N + 1, haveLast, last),
				L"B judged ahead, before A: valid (the chain into N is continuous)");
			Assert::AreEqual(N - 1, last, L"an ahead picture never advances the history");
			Assert::IsNull(Route4k::TermsMotionVerdict(true, true, false, N, N, haveLast, last), L"A after its ahead B: no false resync");
			Assert::AreEqual(N, last, L"the drawn frame advances the history");
			Assert::IsNull(Route4k::TermsMotionVerdict(true, true, true, N, N + 1, haveLast, last), L"B judged after A: valid");
			Assert::AreEqual(N, last);
			Assert::IsNotNull(Route4k::TermsMotionVerdict(true, true, true, N, N + 2, haveLast, last),
				L"an ahead picture that is not the next frame is invalid, visibly");
			Assert::IsNotNull(Route4k::TermsMotionVerdict(true, false, true, N, N + 1, haveLast, last),
				L"no live estimate for B: invalid (the motion floor), visibly");
			Assert::IsNotNull(Route4k::TermsMotionVerdict(false, true, true, N, N + 1, haveLast, last), L"vectors off");
			bool h2 = true; uint64_t l2 = N - 3;
			Assert::IsNotNull(Route4k::TermsMotionVerdict(true, true, true, N, N + 1, h2, l2),
				L"a drop before the drawn frame invalidates its ahead B too");
		}

		// H3: the route's processing target is the processing raster fitted to the delivered raster (never the display size),
		// derived per frame (no fixed ratio); display_fit is the selectable cheaper variant (the old behaviour).
		BEGIN_TEST_METHOD_ATTRIBUTE(RouteTargetsTheProcessingRasterNotTheDisplay)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RouteTargetsTheProcessingRasterNotTheDisplay)
		{
			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			Assert::IsTrue(Route4k::ParseTarget("3840x2160", cfg.target, cfg.rasterW, cfg.rasterH));
			Assert::IsTrue(cfg.target == Route4k::Target::Processing && cfg.rasterW == 3840 && cfg.rasterH == 2160);
			// Native 1080p on a 16:10 display (display fit 2560x1440): always_4k reaches 3840x2160.
			Route4k::PlanResult p = Route4k::Plan(1920, 1080, 1920, 1080, 2560, 1440, false, true, false, cfg);
			Assert::IsTrue(p.shouldRun && p.geometry.dstW == 3840 && p.geometry.dstH == 2160,
				L"H3: always_4k on a sub-4K display goes to the 4K processing raster");
			// 720p and SD PAR (non-square pixels kept: the raster fit is uniform on the delivered raster).
			p = Route4k::Plan(1280, 720, 1280, 720, 2560, 1440, false, true, false, cfg);
			Assert::IsTrue(p.geometry.dstW == 3840 && p.geometry.dstH == 2160);
			p = Route4k::Plan(720, 576, 720, 576, 2560, 1600, false, true, false, cfg);
			Assert::IsTrue(p.geometry.dstW == 2700 && p.geometry.dstH == 2160, L"SD PAR: k = min(3840/720, 2160/576) = 3.75");
			p = Route4k::Plan(1440, 1080, 1440, 1080, 2560, 1440, false, true, false, cfg);
			Assert::IsTrue(p.geometry.dstW == 2880 && p.geometry.dstH == 2160, L"1440x1080 anamorphic: k = 2");
			// Re-based HD in a 4K signal on a 16:10 display: back to the delivered 4K raster (doc 115 A7), not 2560x1440.
			Route4k::Config rb = cfg;
			rb.mode = Route4k::Mode::RebasedOnly;
			p = Route4k::Plan(1920, 1080, 3840, 2160, 2560, 1440, true, true, false, rb);
			Assert::IsTrue(p.shouldRun && p.geometry.dstW == 3840 && p.geometry.dstH == 2160);
			// A larger raster from the tier table is honoured (no hard-coded 4K in the planner).
			Route4k::Config r8 = cfg;
			Assert::IsTrue(Route4k::ParseTarget("7680x4320", r8.target, r8.rasterW, r8.rasterH));
			p = Route4k::Plan(1920, 1080, 1920, 1080, 3840, 2160, false, true, false, r8);
			Assert::IsTrue(p.geometry.dstW == 7680 && p.geometry.dstH == 4320);
			// display_fit: the cheaper variant (the pre-fix behaviour).
			Route4k::Config df = cfg;
			Assert::IsTrue(Route4k::ParseTarget("display_fit", df.target, df.rasterW, df.rasterH));
			p = Route4k::Plan(1920, 1080, 1920, 1080, 2560, 1440, false, true, false, df);
			Assert::IsTrue(p.geometry.dstW == 2560 && p.geometry.dstH == 1440, L"display_fit stops at the display size");
			// Bad values are refused (the caller keeps the default raster).
			Route4k::Target t; int w = 0, h = 0;
			for (const char* bad : { "", "4k", "3840", "x2160", "3840x", "-1x2160", "3840x2160x1" })
				Assert::IsFalse(Route4k::ParseTarget(bad, t, w, h));
			Assert::IsFalse(Route4k::WillDownstreamUpscale(Route4k::Plan(1920, 1080, 1920, 1080, 2560, 1440, false, true, false, cfg),
				1920, 1080, 2560, 1440), L"no double upscale: the end placement does not upscale again after the route");
		}

		// H2: chroma is rebuilt on the coded grid BEFORE the 4K route (the comparison the old chain-order test omitted).
		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaRunsBeforeTheRoute)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaRunsBeforeTheRoute)
		{
			const PipelineSlots::Info& route = PipelineSlots::Get(PipelineSlots::Id::ScalingRoute4k);
			const PipelineSlots::Info& chroma = PipelineSlots::Get(PipelineSlots::Id::ScalingChromaUpscale);
			const PipelineSlots::Info& restore = PipelineSlots::Get(PipelineSlots::Id::RepairTextureRestore);
			const PipelineSlots::Info& rebase = PipelineSlots::Get(PipelineSlots::Id::ScalingRebase);
			Assert::IsTrue(rebase.order < restore.order && restore.order < chroma.order && chroma.order < route.order,
				L"re-base -> coded-grid repairs -> coded-grid chroma -> 4K route (refs/123 B2 step 2)");
			// The contract keeps it under any reorder: chroma needs the coded grid (delivered / encoded), the route gives Processing.
			const PipelineSlots::Contract cc = PipelineSlots::ContractOf(PipelineSlots::Id::ScalingChromaUpscale);
			const PipelineSlots::Contract rc = PipelineSlots::ContractOf(PipelineSlots::Id::ScalingRoute4k);
			Assert::IsTrue((cc.needRes & PipelineSlots::Res::Processing) == 0 && rc.giveRes == PipelineSlots::Res::Processing,
				L"chroma cannot follow the route: it needs the coded grid, the route gives the processing raster");
			// The registry's entrance walk with every placeholder given a component: chroma comes before the route.
			PipelineSlots::Registry registry;
			for (PipelineSlots::Id id : { PipelineSlots::Id::RepairEncoding, PipelineSlots::Id::ScalingRefine,
				PipelineSlots::Id::ScalingChromaUpscale })
			{
				registry.SetComponent(id, true);
				registry.SetEnabled(id, true);
			}
			const std::vector<PipelineSlots::Id>& walk = registry.ActiveEntrance();
			const auto at = [&](PipelineSlots::Id id) { return std::find(walk.begin(), walk.end(), id) - walk.begin(); };
			Assert::IsTrue(at(PipelineSlots::Id::ScalingChromaUpscale) < at(PipelineSlots::Id::ScalingRoute4k));
			Assert::IsTrue(at(PipelineSlots::Id::ScalingRoute4k) < at(PipelineSlots::Id::ScalingRefine));
		}

		// L3: at a non-integer chroma product (odd destination) cw = round(cIn x fx). Because the planes are sampled over their
		// FULL span (W23-NEON-H4), output chroma texel i holds the source chroma at (i + 0.5) cIn / cw, i.e. source luma
		// (i + 0.5) srcW / cw + shift; libplacebo places it at output luma (i + 0.5) dstW / cw + shift_out. With
		// shift_out = ShiftAfterResample(shift, fx) = fx x shift the two are equal for every i: the siting is exact at any ratio
		// (the audit's suspected error does not occur). This pins it, including odd destinations.
		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaSitingErrorBoundedAtOddRatio)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaSitingErrorBoundedAtOddRatio)
		{
			struct Case { int srcW, cIn, dstW; };
			for (const Case& c : { Case{ 1920, 960, 3840 }, Case{ 1280, 640, 3839 }, Case{ 720, 360, 2701 }, Case{ 1440, 720, 2161 } })
			{
				const double fx = static_cast<double>(c.dstW) / c.srcW;
				const int cw = (std::max)(1, static_cast<int>(std::lround(c.cIn * fx)));
				for (double shift : { 0.0, -0.5, 0.25 })
				{
					const double shiftOut = ChromaSiting::ShiftAfterResample(static_cast<float>(shift), fx);
					double worst = 0.0;
					for (int i = 0; i < cw; i += (std::max)(1, cw / 97))
					{
						const double contentLumaOut = fx * ((i + 0.5) * static_cast<double>(c.srcW) / cw + shift);
						const double placedLumaOut = (i + 0.5) * static_cast<double>(c.dstW) / cw + shiftOut;
						worst = (std::max)(worst, std::fabs(contentLumaOut - placedLumaOut));
					}
					Assert::IsTrue(worst < 1e-3, L"L3: chroma siting exact at any ratio (float shift rounding only)");
				}
			}
		}
	};
}
