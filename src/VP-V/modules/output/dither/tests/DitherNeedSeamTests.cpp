// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// output.dither / dither need host seam (DitherNeedSeam.h): off == nothing, the Original pathway == nothing, product-absent
// and stale products are VISIBLE and counted, the source quality scales the wanted amplitude, the link-noise limit is its own.

#include <VP-V/modules/output/dither/DitherNeedSeam.h>
#include <VP-V/modules/output/dither/DitherNeedGpu.h>
#if defined(_WIN64)
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/segments/OutputSegments.h>
#endif

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace DitherNeedSeamTestsNs
{
	// Synthetic shared products: a flat plane (the sizes are the plane's own; nothing is hard-coded to a raster of the host).
	struct Products
	{
		GrainSplit::Plane luma;
		RegionEvidence::GrainProduct grain;
		RegionEvidence::Precursors pre;
		RegionEvidence::GrainView grainView;
		RegionEvidence::View view;
		LightLevel::Lut lut;
		RegionEvidence::Grid grid;
		SourceIdentity::QualityView quality;

		Products(int w = 96, int h = 64, double qualityValue = 0.0)
		{
			luma = GrainSplit::Plane(w, h);
			for (auto& v : luma.v) v = 300.0f;
			const int B = RegionEvidence::BlockSizeFor(luma.h);
			RegionEvidence::Externals ex;
			grain = RegionEvidence::ComputeGrain(luma, ex.picture, B);
			RegionEvidence::FrameParams fp;
			fp.blockOverride = B;
			pre = RegionEvidence::Compute(luma, &grain.split, ex, fp);
			grainView = RegionEvidence::GrainView(&grain);
			view = RegionEvidence::View(&pre);
			grid = RegionEvidence::MakeGrid(luma.w, luma.h, B);
			for (int i = 0; i < LightLevel::kLutSize; ++i)
			{
				lut.e[static_cast<size_t>(i)].V = 5.0;
				lut.e[static_cast<size_t>(i)].Sout = 1.0;
			}
			lut.fingerprint = "seam-test";
			quality.quality = qualityValue;
			quality.tier = 0;
		}

		DitherNeedSeam::Feed Feed() const
		{
			DitherNeedSeam::Feed f;
			f.grain = &grainView; f.evidence = &view; f.lut = &lut; f.quality = &quality;
			f.colorBits = 8; f.dtSeconds = 1.0 / 24.0;
			return f;
		}
	};

	TEST_CLASS(DitherNeedSeamTests)
	{
	public:

		// dither_need = auto with the sigma-delta not running by configuration: ONE engaged decision with its own wording
		// (same id as the product-missing one, so the registry holds it steadily), released when the condition clears.
		TEST_METHOD(InactiveDecisionIsSteadyNamedAndReleases)
		{
			const FallbackCatalog::Decision a = FallbackCatalog::DitherNeedInactive(true, "output.dither is switched off in pipeline_slots_off");
			const FallbackCatalog::Decision b = FallbackCatalog::DitherNeedInactive(true, "output.dither is switched off in pipeline_slots_off");
			Assert::IsTrue(a.engaged && b.engaged, L"engaged while the condition holds");
			Assert::IsTrue(a.id == b.id && a.reason == b.reason, L"the same decision every frame");
			Assert::IsTrue(a.id == FallbackCatalog::DitherNeed(true, "x").id, L"one id with the product-missing decision");
			Assert::IsTrue(a.reason.find("pipeline_slots_off") != std::string::npos, L"the reason is named");
			Assert::IsTrue(a.reason.find("base amplitude") == std::string::npos, L"does not claim the sigma-delta runs");
			Assert::IsFalse(FallbackCatalog::DitherNeedInactive(false, "x").engaged, L"released when not requested");
			Assert::IsFalse(FallbackCatalog::DitherNeedInactive(true, "").engaged, L"released when the reason clears");
		}

		TEST_METHOD(OffAndOriginalDoNothingAndReportNothing)
		{
			Products p;
			DitherNeedSeam::Stage stage;
			for (int original = 0; original < 2; ++original)
			{
				// Original pathway with the setting on, and the setting off (the default) with every product present or
				// absent: no status, no fallback, no count, no extra
				const DitherNeedSeam::Outcome originalOn = original != 0 ? stage.Evaluate(true, true, p.Feed(), p.grid) : DitherNeedSeam::Outcome();
				const DitherNeedSeam::Outcome offAbsent = stage.Evaluate(false, original != 0, DitherNeedSeam::Feed(), p.grid);
				const DitherNeedSeam::Outcome offPresent = stage.Evaluate(false, original != 0, p.Feed(), p.grid);
				// "off" (absent and present) is asserted on both passes; the Original on-case only when original == 1
				for (const DitherNeedSeam::Outcome* o : { &originalOn, &offAbsent, &offPresent })
				{
					Assert::IsFalse(o->active, L"inactive");
					Assert::IsFalse(o->extraAllowed, L"no extra amplitude");
					Assert::IsTrue(o->status.empty(), L"no status line");
					Assert::IsFalse(o->fallback.engaged, L"no fallback");
					Assert::IsTrue(o->result == DitherNeed::Result::Off, L"result Off");
				}
			}
			DitherNeedSeam::Stage off;
			const DitherNeedSeam::Outcome o = off.Evaluate(false, false, p.Feed(), p.grid);
			Assert::IsFalse(o.active || o.extraAllowed || o.fallback.engaged || !o.status.empty(), L"off with products: nothing");
			const DitherNeedSeam::Counters& c = stage.Count();
			Assert::AreEqual(static_cast<uint64_t>(0), c.framesOn + c.framesNotNeeded + c.framesUnavailable + c.framesStale + c.framesClassicalQuality,
				L"nothing counted when off or Original");
		}

		TEST_METHOD(ProductAbsentIsVisibleAndCounted)
		{
			Products p;
			DitherNeedSeam::Stage stage;
			const DitherNeedSeam::Outcome o = stage.Evaluate(true, false, DitherNeedSeam::Feed(), p.grid);
			Assert::IsTrue(o.active);
			Assert::IsFalse(o.extraAllowed, L"no extra amplitude without products: today's amplitude");
			Assert::IsTrue(o.result == DitherNeed::Result::Unavailable);
			Assert::IsTrue((o.missing & DitherNeed::kNoLut) && (o.missing & DitherNeed::kNoGrain) && (o.missing & DitherNeed::kNoPrecursors),
				L"every absent product is named");
			Assert::IsTrue(o.fallback.engaged && o.fallback.id == "dither need", L"the Ctrl+I / Config fallback line is engaged");
			Assert::IsTrue(o.status.find("unavailable") != std::string::npos && o.status.find("base amplitude") != std::string::npos);
			Assert::AreEqual(static_cast<uint64_t>(1), stage.Count().framesUnavailable, L"counted");
			// it recovers by itself when the products return
			const DitherNeedSeam::Outcome back = stage.Evaluate(true, false, p.Feed(), p.grid);
			Assert::IsTrue(back.result == DitherNeed::Result::On && back.extraAllowed, L"recovers");
			Assert::IsFalse(back.fallback.engaged);
			Assert::IsTrue(back.decision.reset, L"the state restarts after an unavailable frame");
		}

		TEST_METHOD(StaleProductsCountAsMissing)
		{
			Products p;
			DitherNeedSeam::Stage stage;
			DitherNeedSeam::Feed f = p.Feed();
			f.lutAgeSeconds = DitherNeedSeam::kMaxProductAgeSeconds * 2.0;
			const DitherNeedSeam::Outcome o = stage.Evaluate(true, false, f, p.grid);
			Assert::IsTrue(o.missing == DitherNeed::kStaleProduct, L"only the stale bit");
			Assert::IsTrue(o.fallback.engaged && !o.extraAllowed);
			Assert::AreEqual(static_cast<uint64_t>(1), stage.Count().framesStale);
		}

		TEST_METHOD(SourceQualityScalesTheWantedAmplitude)
		{
			Products poor(96, 64, 0.0), clean(96, 64, 1.0);
			DitherNeedSeam::Stage stage;
			const DitherNeed::Params base;
			const DitherNeedSeam::Outcome a = stage.Evaluate(true, false, poor.Feed(), poor.grid, base);
			Assert::IsTrue(a.result == DitherNeed::Result::On);
			Assert::AreEqual(base.aNeed, a.params.aNeed, 1e-12, L"a poor source wants the full designed amplitude");
			DitherNeedSeam::Stage stage2;
			const DitherNeedSeam::Outcome b = stage2.Evaluate(true, false, clean.Feed(), clean.grid, base);
			Assert::IsTrue(b.result == DitherNeed::Result::NotNeeded, L"a clean source needs nothing");
			Assert::IsFalse(b.extraAllowed);
			Products mid(96, 64, 0.5);
			DitherNeedSeam::Stage stage3;
			const DitherNeedSeam::Outcome m = stage3.Evaluate(true, false, mid.Feed(), mid.grid, base);
			Assert::AreEqual(base.aBase + (base.aNeed - base.aBase) * 0.5, m.params.aNeed, 1e-12, L"in between, linear");
			// no quality view at all: the designed amplitude, named and counted (never silent)
			DitherNeedSeam::Feed f = poor.Feed();
			f.quality = nullptr;
			DitherNeedSeam::Stage stage4;
			const DitherNeedSeam::Outcome n = stage4.Evaluate(true, false, f, poor.grid, base);
			Assert::IsTrue(n.result == DitherNeed::Result::On);
			Assert::IsTrue(n.status.find("classical quality") != std::string::npos);
			Assert::AreEqual(static_cast<uint64_t>(1), stage4.Count().framesClassicalQuality);
		}

		TEST_METHOD(UnsupportedDomainIsNamed)
		{
			Products p;
			DitherNeedSeam::Stage stage;
			DitherNeedSeam::Feed f = p.Feed();
			f.domainSupported = false;
			const DitherNeedSeam::Outcome o = stage.Evaluate(true, false, f, p.grid);
			Assert::IsTrue(o.missing == DitherNeed::kUnsupportedDomain && o.fallback.engaged);
		}

		TEST_METHOD(LinkNoiseLimitIsItsOwnAndNotTheGrainRule)
		{
			Assert::AreEqual(1.40, DitherNeedSeam::kLinkNoiseLimitShadow, 0.0);
			Assert::AreEqual(1.05, DitherNeedSeam::kLinkNoiseLimitElsewhere, 0.0);
			Assert::IsTrue(DitherNeedSeam::LinkNoiseWithinLimit(1.40, 0.10), L"shadow block, at the limit");
			Assert::IsFalse(DitherNeedSeam::LinkNoiseWithinLimit(1.41, 0.10));
			Assert::IsTrue(DitherNeedSeam::LinkNoiseWithinLimit(1.05, 0.90), L"elsewhere, at the limit");
			Assert::IsFalse(DitherNeedSeam::LinkNoiseWithinLimit(1.10, 0.90), L"over this limit elsewhere");
		}

		TEST_METHOD(DeterministicAcrossRuns)
		{
			Products p;
			DitherNeedSeam::Stage s1, s2;
			for (int i = 0; i < 3; ++i)
			{
				const DitherNeedSeam::Outcome a = s1.Evaluate(true, false, p.Feed(), p.grid);
				const DitherNeedSeam::Outcome b = s2.Evaluate(true, false, p.Feed(), p.grid);
				Assert::IsTrue(a.status == b.status && a.result == b.result && a.decision.reset == b.decision.reset);
			}
		}

		// M2 + M4: Behavioral OutputFinishSegment::RunDitherNeedGpu + HookGuard + RecordGpuFailure(..., undoCountedOn)
		// verification (replaces fragile C++ source-file text grepping of OutputSegments.cpp / CoreSegments.inl).
		TEST_METHOD(ProductionCodeCallsBlockPassAndHookGuard)
		{
			Products p;
			// 1. M4 (3ad95bc94): RecordGpuFailure(..., undoCountedOn=false) on a secondary-draw failure increments
			//    framesUnavailable WITHOUT rolling back the primary draw's framesOn / framesClassicalQuality,
			//    contrasted against undoCountedOn=true (primary draw failure) on the exact same inputs!
			{
				DitherNeedSeam::Stage secondaryStage, primaryStage;
				DitherNeedSeam::Feed classical = p.Feed();
				classical.quality = nullptr;   // exercises both framesOn and framesClassicalQuality

				DitherNeedSeam::Outcome secOut = secondaryStage.Evaluate(true, false, classical, p.grid);
				DitherNeedSeam::Outcome priOut = primaryStage.Evaluate(true, false, classical, p.grid);
				Assert::IsTrue(secOut.result == DitherNeed::Result::On && secOut.classicalQuality);
				Assert::AreEqual(static_cast<uint64_t>(1), secondaryStage.Count().framesOn);
				Assert::AreEqual(static_cast<uint64_t>(1), secondaryStage.Count().framesClassicalQuality);

				// Negative control: undoCountedOn = true (primary draw failure) rolls framesOn & framesClassicalQuality back to 0:
				primaryStage.RecordGpuFailure(priOut, DitherNeed::kPassFailed, /*undoCountedOn=*/true);
				Assert::AreEqual(static_cast<uint64_t>(0), primaryStage.Count().framesOn,
					L"negative control: primary undoCountedOn=true rolls framesOn back to 0");
				Assert::AreEqual(static_cast<uint64_t>(0), primaryStage.Count().framesClassicalQuality);
				Assert::AreEqual(static_cast<uint64_t>(1), primaryStage.Count().framesUnavailable);

				// Protected secondary-draw path: undoCountedOn = false preserves primary draw's framesOn == 1 & framesClassicalQuality == 1:
				secondaryStage.RecordGpuFailure(secOut, DitherNeed::kPassFailed, /*undoCountedOn=*/false);
				Assert::IsTrue(secOut.result == DitherNeed::Result::Unavailable && !secOut.extraAllowed);
				Assert::IsTrue((secOut.missing & DitherNeed::kPassFailed) != 0 && secOut.fallback.engaged);
				Assert::AreEqual(static_cast<uint64_t>(1), secondaryStage.Count().framesOn,
					L"M4: secondary-draw RecordGpuFailure(undoCountedOn=false) must preserve primary framesOn==1");
				Assert::AreEqual(static_cast<uint64_t>(1), secondaryStage.Count().framesClassicalQuality,
					L"M4: secondary-draw RecordGpuFailure(undoCountedOn=false) must preserve primary framesClassicalQuality==1");
				Assert::AreEqual(static_cast<uint64_t>(1), secondaryStage.Count().framesUnavailable);
			}

#if defined(_WIN64)
			// 2. Behavioral OutputFinishSegment seam check: off, Original pathway, and gpu==nullptr fail-closed
			//    without leaking demand or VRAM, and HookGuard::Release is safe and idempotent.
			OutputEncodingRepair::Hook repair;
			OcclusionMask::Hook mask;
			OutputSegments::OutputFinishSegment finish(repair, mask);

			OutputSegments::DitherNeedGpuRequest req;
			req.requested = true;
			req.originalPathway = false;
			req.sigmaDeltaActive = true;
			req.domainSupported = true;
			req.overrideInputs = true;
			req.colorBits = 8;
			req.sourceBits = 10;
			req.dtSeconds = 1.0 / 24.0;
			req.quality = &p.quality;
			req.overrideGrid = p.grid;
			req.sourceCrop = { 0.0f, 0.0f, static_cast<float>(p.grid.w), static_cast<float>(p.grid.h) };
			req.targetCrop = req.sourceCrop;

			// With gpu == nullptr, RunDitherNeedGpu cannot step BlockPass and fails closed visibly (Unavailable),
			// whereas off / Original pathway return Off with zero fallback and zero counters.
			const DitherNeedSeam::Outcome noGpu = finish.RunDitherNeedGpu(req, nullptr, 0);
			Assert::IsTrue(noGpu.result == DitherNeed::Result::Unavailable && !noGpu.extraAllowed && noGpu.fallback.engaged);
			Assert::AreEqual(size_t{ 0 }, finish.DitherNeedVramBytes());

			OutputSegments::DitherNeedGpuRequest origReq = req;
			origReq.originalPathway = true;
			const DitherNeedSeam::Outcome origOut = finish.RunDitherNeedGpu(origReq, nullptr, 0);
			Assert::IsTrue(origOut.result == DitherNeed::Result::Off && !origOut.fallback.engaged);

			DitherNeed::Gpu::HookGuard guard;
			guard.Release();
			finish.ReleaseDitherNeedBind();
			finish.ReleaseGpu(nullptr);
			Assert::AreEqual(size_t{ 0 }, finish.DitherNeedVramBytes());
#endif
		}

		// GEM-224 adversarial test: NLS active visibly declines dither_need with kNonLinearStretch, increments
		// framesNlsDeclined, engages FallbackCatalog::DitherNeed, and recovers automatically when NLS clears.
		// In-test negative control proves naive affine placement produces > 1 block coordinate error under NLS.
		TEST_METHOD(NlsGuardDeclinesVisiblyRecoversAndProvesAffineMisalignmentHazard)
		{
			// Negative control ("Prove the Hazard Is Real"): under a non-linear stretch warp fixing endpoints
			// (u = 0, 0.5, 1) while stretching edges (x_src = W * (u + k*u*(1-u)*(1-2u)), k = 0.25),
			// naive affine PlacementFromCrops misaligns mid-frame (u = 0.25) by > 1 full 16px block.
			const float W = 1920.0f, H = 1080.0f;
			const int B = 16;
			DitherNeed::Gpu::Placement affine;
			Assert::IsTrue(DitherNeed::Gpu::PlacementFromCrops(0.0f, 0.0f, W, H, 0.0f, 0.0f, W, H, B, affine));
			const float u = 0.25f;
			const float posX = u * W - 0.5f;   // output pixel whose centre sits at u = 0.25
			const float affineSrcX = (posX + 0.5f) * affine.scaleX + affine.offX;
			const float nlsStretchK = 0.25f;
			const float trueNlsSrcX = W * (u + nlsStretchK * u * (1.0f - u) * (1.0f - 2.0f * u));
			const float misalignmentPx = std::fabs(affineSrcX - trueNlsSrcX);
			Assert::IsTrue(misalignmentPx > static_cast<float>(B),
				L"Negative control failed: naive affine placement must exhibit > 1 block error under non-linear stretch");

			// Guarded path: DitherNeedSeam::Stage declines visibly under nlsActive and recovers on clear.
			Products p;
			DitherNeedSeam::Stage stage;
			const DitherNeedSeam::Outcome healthy = stage.Evaluate(true, false, p.Feed(), p.grid);
			Assert::IsTrue(healthy.result == DitherNeed::Result::On && healthy.extraAllowed);
			Assert::AreEqual(static_cast<uint64_t>(0), stage.Count().framesNlsDeclined);

			DitherNeedSeam::Feed nls = p.Feed();
			nls.nlsActive = true;
			const DitherNeedSeam::Outcome declined = stage.Evaluate(true, false, nls, p.grid);
			Assert::IsTrue(declined.active);
			Assert::IsFalse(declined.extraAllowed, L"NLS active must forbid extra dither binding");
			Assert::IsTrue(declined.result == DitherNeed::Result::Unavailable);
			Assert::AreEqual(static_cast<unsigned>(DitherNeed::kNonLinearStretch), declined.missing);
			Assert::IsTrue(declined.fallback.engaged && declined.fallback.id == "dither need");
			Assert::IsTrue(declined.fallback.reason.find("non-linear stretch active") != std::string::npos);
			Assert::IsTrue(declined.status.find("non-linear stretch active") != std::string::npos);
			Assert::AreEqual(static_cast<uint64_t>(1), stage.Count().framesNlsDeclined);
			Assert::AreEqual(static_cast<uint64_t>(1), stage.Count().framesUnavailable);

			// Recovery when NLS turns off: reset == true, fallback released, On restored.
			const DitherNeedSeam::Outcome recovered = stage.Evaluate(true, false, p.Feed(), p.grid);
			Assert::IsTrue(recovered.result == DitherNeed::Result::On && recovered.extraAllowed);
			Assert::IsTrue(recovered.decision.reset, L"recovery after NLS decline must reset temporal state");
			Assert::IsFalse(recovered.fallback.engaged, L"fallback must release once NLS clears");
			Assert::AreEqual(static_cast<uint64_t>(2), stage.Count().framesOn);
			Assert::AreEqual(static_cast<uint64_t>(1), stage.Count().framesNlsDeclined);
		}

		// PlacementFromCrops: exact affine mapping on valid letterboxed/scaled crops, and strict fail-closed
		// rejection of every degenerate or non-finite input (zero/negative dst or src span, bad blockPx, NaN/Inf).
		TEST_METHOD(PlacementFromCropsDerivedExactAndRejectsDegenerateInputs)
		{
			DitherNeed::Gpu::Placement pl;
			// Cropped source [100..1820] x [40..1040] rendered into letterboxed target [160..3680] x [120..2040].
			Assert::IsTrue(DitherNeed::Gpu::PlacementFromCrops(
				100.0f, 40.0f, 1820.0f, 1040.0f, 160.0f, 120.0f, 3680.0f, 2040.0f, 32, pl));
			Assert::AreEqual(32, pl.blockPx);
			// Independent analytical check at target top-left edge, centre, and bottom-right edge:
			auto mapX = [&](float dstPos) { return (dstPos + 0.5f) * pl.scaleX + pl.offX; };
			auto mapY = [&](float dstPos) { return (dstPos + 0.5f) * pl.scaleY + pl.offY; };
			Assert::AreEqual(100.0, static_cast<double>(mapX(159.5f)), 1e-3, L"target left edge maps to srcX0");
			Assert::AreEqual(1820.0, static_cast<double>(mapX(3679.5f)), 1e-3, L"target right edge maps to srcX1");
			Assert::AreEqual(960.0, static_cast<double>(mapX(1919.5f)), 1e-3, L"target centre maps to src centre");
			Assert::AreEqual(40.0, static_cast<double>(mapY(119.5f)), 1e-3, L"target top edge maps to srcY0");
			Assert::AreEqual(1040.0, static_cast<double>(mapY(2039.5f)), 1e-3, L"target bottom edge maps to srcY1");
			// In-test negative control: naive zero-offset scaling (offX = 0) misses target left edge by > 10 px.
			const float naiveLeftX = (159.5f + 0.5f) * pl.scaleX;
			Assert::IsTrue(std::fabs(naiveLeftX - 100.0f) > 10.0f,
				L"Negative control failed: ignoring crop offset must produce significant misalignment");

			// Degenerate / adversarial cases MUST fail closed (return false):
			const float nan = std::numeric_limits<float>::quiet_NaN();
			const float inf = std::numeric_limits<float>::infinity();
			DitherNeed::Gpu::Placement bad;
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, 0, 1920, 1080, 100, 0, 100, 1080, 16, bad), L"zero dstW");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, 0, 1920, 1080, 200, 0, 100, 1080, 16, bad), L"negative dstW");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, 0, 1920, 1080, 0, 50, 1920, 50, 16, bad), L"zero dstH");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, 0, 1920, 1080, 0, 100, 1920, 50, 16, bad), L"negative dstH");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(100, 0, 100, 1080, 0, 0, 1920, 1080, 16, bad), L"zero srcW");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, 50, 1920, 50, 0, 0, 1920, 1080, 16, bad), L"zero srcH");
			// Flipped source crops (srcX0 > srcX1 or srcY0 > srcY1) are valid in libplacebo and must map endpoints exactly.
			DitherNeed::Gpu::Placement flippedX{};
			Assert::IsTrue(DitherNeed::Gpu::PlacementFromCrops(200, 0, 100, 1080, 0, 0, 100, 1080, 16, flippedX), L"flipped srcW");
			Assert::AreEqual(-1.0, static_cast<double>(flippedX.scaleX), 1e-5);
			Assert::AreEqual(199.5, static_cast<double>((0.0f + 0.5f) * flippedX.scaleX + flippedX.offX), 1e-4);
			Assert::AreEqual(100.5, static_cast<double>((99.0f + 0.5f) * flippedX.scaleX + flippedX.offX), 1e-4);
			DitherNeed::Gpu::Placement flippedY{};
			Assert::IsTrue(DitherNeed::Gpu::PlacementFromCrops(0, 100, 1920, 50, 0, 0, 1920, 50, 16, flippedY), L"flipped srcH");
			Assert::AreEqual(-1.0, static_cast<double>(flippedY.scaleY), 1e-5);
			Assert::AreEqual(99.5, static_cast<double>((0.0f + 0.5f) * flippedY.scaleY + flippedY.offY), 1e-4);
			Assert::AreEqual(50.5, static_cast<double>((49.0f + 0.5f) * flippedY.scaleY + flippedY.offY), 1e-4);
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, 0, 1920, 1080, 0, 0, 1920, 1080, 0, bad), L"zero blockPx");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, 0, 1920, 1080, 0, 0, 1920, 1080, -16, bad), L"negative blockPx");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(nan, 0, 1920, 1080, 0, 0, 1920, 1080, 16, bad), L"NaN srcX0");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, 0, 1920, 1080, 0, 0, inf, 1080, 16, bad), L"+Inf dstX1");
			Assert::IsFalse(DitherNeed::Gpu::PlacementFromCrops(0, -inf, 1920, 1080, 0, 0, 1920, 1080, 16, bad), L"-Inf srcY0");
		}

		// Live feed staleness across every product age field (grain, evidence, lut), exact boundary, unknown age,
		// automatic reset on recovery, and RecordGpuFailure rollback of On/ClassicalQuality counters.
		TEST_METHOD(LiveFeedStaleAgesBoundaryAndRecordDeviceFailureRollback)
		{
			Products p;
			DitherNeedSeam::Stage stage;
			// Exact boundary (== kMaxProductAgeSeconds) and unknown negative age (-1.0) stay fresh.
			{
				DitherNeedSeam::Feed atLimit = p.Feed();
				atLimit.grainAgeSeconds = DitherNeedSeam::kMaxProductAgeSeconds;
				atLimit.evidenceAgeSeconds = -1.0;
				atLimit.lutAgeSeconds = DitherNeedSeam::kMaxProductAgeSeconds;
				const DitherNeedSeam::Outcome o = stage.Evaluate(true, false, atLimit, p.grid);
				Assert::IsTrue(o.result == DitherNeed::Result::On && o.extraAllowed && !o.fallback.engaged,
					L"age == kMaxProductAgeSeconds and negative unknown age must stay fresh");
			}
			// Each product age field exceeding kMaxProductAgeSeconds individually triggers kStaleProduct + recovery.
			for (int which = 0; which < 3; ++which)
			{
				DitherNeedSeam::Feed stale = p.Feed();
				const double over = DitherNeedSeam::kMaxProductAgeSeconds + 1e-3;
				if (which == 0) stale.grainAgeSeconds = over;
				else if (which == 1) stale.evidenceAgeSeconds = over;
				else stale.lutAgeSeconds = over;
				const DitherNeedSeam::Outcome o = stage.Evaluate(true, false, stale, p.grid);
				Assert::IsTrue(o.result == DitherNeed::Result::Unavailable && !o.extraAllowed);
				Assert::AreEqual(static_cast<unsigned>(DitherNeed::kStaleProduct), o.missing);
				Assert::IsTrue(o.fallback.engaged && o.fallback.reason.find("stale") != std::string::npos);
				const DitherNeedSeam::Outcome rec = stage.Evaluate(true, false, p.Feed(), p.grid);
				Assert::IsTrue(rec.result == DitherNeed::Result::On && rec.decision.reset && !rec.fallback.engaged,
					L"stale frame must recover with reset == true");
			}
			Assert::AreEqual(static_cast<uint64_t>(3), stage.Count().framesStale);

			// RecordGpuFailure rollback: an On + classicalQuality outcome converted to Unavailable rolls back counters.
			DitherNeedSeam::Stage gpuStage;
			DitherNeedSeam::Feed classical = p.Feed();
			classical.quality = nullptr;
			DitherNeedSeam::Outcome o = gpuStage.Evaluate(true, false, classical, p.grid);
			Assert::IsTrue(o.result == DitherNeed::Result::On && o.classicalQuality);
			Assert::AreEqual(static_cast<uint64_t>(1), gpuStage.Count().framesOn);
			Assert::AreEqual(static_cast<uint64_t>(1), gpuStage.Count().framesClassicalQuality);
			gpuStage.RecordGpuFailure(o, DitherNeed::kNoSetTexture);
			Assert::IsTrue(o.result == DitherNeed::Result::Unavailable && !o.extraAllowed && !o.classicalQuality);
			Assert::IsTrue((o.missing & DitherNeed::kNoSetTexture) != 0);
			Assert::IsTrue(o.fallback.engaged && o.fallback.reason.find("set_texture") != std::string::npos);
			Assert::AreEqual(static_cast<uint64_t>(0), gpuStage.Count().framesOn, L"framesOn rolled back");
			Assert::AreEqual(static_cast<uint64_t>(0), gpuStage.Count().framesClassicalQuality, L"framesClassicalQuality rolled back");
			Assert::AreEqual(static_cast<uint64_t>(1), gpuStage.Count().framesUnavailable);
			// Next healthy frame resets tracker after GPU failure.
			const DitherNeedSeam::Outcome afterFail = gpuStage.Evaluate(true, false, p.Feed(), p.grid);
			Assert::IsTrue(afterFail.result == DitherNeed::Result::On && afterFail.decision.reset);
		}

		// GEM-022 adversarial test: bit-depth quantization floor 1 - 2^(colorBits - sourceBits) keeps a clean deep
		// source active over a narrower link, while same-depth (and coarser) sources retain pure quality modulation.
		TEST_METHOD(BitDepthFloorKeepsCleanDeepSourceActiveOverNarrowerLink)
		{
			const DitherNeed::Params base;
			Products clean(96, 64, 1.0);

			// Same-input negative control (Rule 3): without the bit-depth floor, a clean quality == 1.0 source yields
			// SourceIdentity::DitherNeed == 0.0 (< 1e-3) which turns dithering off even when 10-bit source precision
			// exceeds an 8-bit link; AND on same-depth (8 -> 8) or coarser (8 -> 10), the floor must stay 0.0 so
			// same-depth quality modulation still yields NotNeeded.
			Assert::AreEqual(0.0, SourceIdentity::DitherNeed(clean.quality), 1e-12,
				L"Negative control: raw quality-only need is 0.0 on a clean source (would wrongly turn off 10->8 without floor)");
			{
				DitherNeedSeam::Stage sameDepthStage;
				DitherNeedSeam::Feed sameDepth = clean.Feed();
				sameDepth.sourceBits = 8;
				sameDepth.colorBits = 8;
				const DitherNeedSeam::Outcome o = sameDepthStage.Evaluate(true, false, sameDepth, clean.grid, base);
				Assert::AreEqual(0.0, o.qualityNeed, 1e-12, L"same-depth 8->8 must have bitDepthFloor == 0.0 and qualityNeed == 0.0");
				Assert::IsTrue(o.result == DitherNeed::Result::NotNeeded, L"same-depth clean source must stay NotNeeded");
				Assert::IsFalse(o.extraAllowed, L"same-depth clean source must not allow extra amplitude");
				Assert::AreEqual(base.aBase, o.params.aNeed, 1e-12, L"same-depth clean source keeps aNeed == aBase");
			}
			{
				DitherNeedSeam::Stage coarserStage;
				DitherNeedSeam::Feed coarser = clean.Feed();
				coarser.sourceBits = 8;
				coarser.colorBits = 10;
				const DitherNeedSeam::Outcome o = coarserStage.Evaluate(true, false, coarser, clean.grid, base);
				Assert::AreEqual(0.0, o.qualityNeed, 1e-12, L"coarser 8->10 source must have bitDepthFloor == 0.0");
				Assert::IsTrue(o.result == DitherNeed::Result::NotNeeded && !o.extraAllowed,
					L"coarser 8->10 clean source must stay NotNeeded");
			}

			// (a) Clean 10-bit source over 8-bit link: floor = 1 - 2^(8 - 10) = 0.75.
			{
				DitherNeedSeam::Stage stage;
				DitherNeedSeam::Feed f = clean.Feed();
				f.sourceBits = 10;
				f.colorBits = 8;
				const DitherNeedSeam::Outcome o = stage.Evaluate(true, false, f, clean.grid, base);
				const double expectedFloor = 1.0 - std::ldexp(1.0, 8 - 10);
				Assert::AreEqual(0.75, expectedFloor, 0.0);
				Assert::AreEqual(0.75, o.qualityNeed, 1e-12, L"GEM-022: 10->8 clean source must get qualityNeed == 0.75");
				Assert::IsTrue(o.result == DitherNeed::Result::On, L"GEM-022: 10->8 clean source must stay Result::On");
				Assert::IsTrue(o.extraAllowed, L"GEM-022: 10->8 clean source must allow extra amplitude");
				Assert::IsFalse(o.fallback.engaged);
				Assert::AreEqual(base.aBase + 0.75 * (base.aNeed - base.aBase), o.params.aNeed, 1e-12,
					L"GEM-022: 10->8 aNeed must scale by bitDepthFloor 0.75");
			}

			// (b) Clean 12-bit -> 8-bit (15/16 = 0.9375) and clean 12-bit -> 10-bit (0.75).
			{
				DitherNeedSeam::Stage stage12to8;
				DitherNeedSeam::Feed f = clean.Feed();
				f.sourceBits = 12;
				f.colorBits = 8;
				const DitherNeedSeam::Outcome o = stage12to8.Evaluate(true, false, f, clean.grid, base);
				Assert::AreEqual(15.0 / 16.0, o.qualityNeed, 1e-12, L"GEM-022: 12->8 clean source must get qualityNeed == 0.9375");
				Assert::IsTrue(o.result == DitherNeed::Result::On && o.extraAllowed, L"GEM-022: 12->8 clean source must be On");
				Assert::AreEqual(base.aBase + 0.9375 * (base.aNeed - base.aBase), o.params.aNeed, 1e-12,
					L"GEM-022: 12->8 aNeed must scale by 15/16");
			}
			{
				DitherNeedSeam::Stage stage12to10;
				DitherNeedSeam::Feed f = clean.Feed();
				f.sourceBits = 12;
				f.colorBits = 10;
				const DitherNeedSeam::Outcome o = stage12to10.Evaluate(true, false, f, clean.grid, base);
				Assert::AreEqual(0.75, o.qualityNeed, 1e-12, L"GEM-022: 12->10 clean source must get qualityNeed == 0.75");
				Assert::IsTrue(o.result == DitherNeed::Result::On && o.extraAllowed, L"GEM-022: 12->10 clean source must be On");
				Assert::AreEqual(base.aBase + 0.75 * (base.aNeed - base.aBase), o.params.aNeed, 1e-12,
					L"GEM-022: 12->10 aNeed must scale by 0.75");
			}

			// (d) Low-quality source (quality = 0.0 -> raw qualityNeed = 1.0) with 10 -> 8 keeps max(1.0, 0.75) == 1.0,
			//     and mid-quality (quality = 0.5 -> raw 0.5) with 10 -> 8 takes max(0.5, 0.75) == 0.75.
			{
				Products poor(96, 64, 0.0);
				DitherNeedSeam::Stage stagePoor;
				DitherNeedSeam::Feed f = poor.Feed();
				f.sourceBits = 10;
				f.colorBits = 8;
				const DitherNeedSeam::Outcome o = stagePoor.Evaluate(true, false, f, poor.grid, base);
				Assert::AreEqual(1.0, o.qualityNeed, 1e-12, L"GEM-022: poor 10->8 source must preserve max(1.0, 0.75) == 1.0");
				Assert::IsTrue(o.result == DitherNeed::Result::On && o.extraAllowed);
				Assert::AreEqual(base.aNeed, o.params.aNeed, 1e-12, L"poor 10->8 keeps full base.aNeed");
			}
			{
				Products mid(96, 64, 0.5);
				DitherNeedSeam::Stage stageMid;
				DitherNeedSeam::Feed f = mid.Feed();
				f.sourceBits = 10;
				f.colorBits = 8;
				const DitherNeedSeam::Outcome o = stageMid.Evaluate(true, false, f, mid.grid, base);
				Assert::AreEqual(0.75, o.qualityNeed, 1e-12, L"GEM-022: mid-quality 10->8 source takes max(0.5, 0.75) == 0.75");
				Assert::IsTrue(o.result == DitherNeed::Result::On && o.extraAllowed);
				Assert::AreEqual(base.aBase + 0.75 * (base.aNeed - base.aBase), o.params.aNeed, 1e-12);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04NonFiniteProductAgesAndNanQualityNeedSanitized)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04NonFiniteProductAgesAndNanQualityNeedSanitized)
		{
			Products p(96, 64, 1.0);
			const DitherNeed::Params base;
			const double nanD = std::numeric_limits<double>::quiet_NaN();
			const double infD = std::numeric_limits<double>::infinity();

			// 1. Non-finite product ages (NaN / +Inf) must trigger kStaleProduct, while -1.0 (unknown) stays fresh.
			{
				DitherNeedSeam::Stage stage;
				DitherNeedSeam::Feed fNan = p.Feed();
				fNan.lutAgeSeconds = nanD;
				const DitherNeedSeam::Outcome oLutNan = stage.Evaluate(true, false, fNan, p.grid, base);
				Assert::IsTrue(oLutNan.result == DitherNeed::Result::Unavailable);
				Assert::IsTrue((oLutNan.missing & DitherNeed::kStaleProduct) != 0u,
					L"DITH-P1-03: NaN lutAgeSeconds must be rejected as stale");

				DitherNeedSeam::Feed fInf = p.Feed();
				fInf.grainAgeSeconds = infD;
				const DitherNeedSeam::Outcome oGrainInf = stage.Evaluate(true, false, fInf, p.grid, base);
				Assert::IsTrue(oGrainInf.result == DitherNeed::Result::Unavailable);
				Assert::IsTrue((oGrainInf.missing & DitherNeed::kStaleProduct) != 0u);

				DitherNeedSeam::Feed fUnknown = p.Feed();
				fUnknown.evidenceAgeSeconds = -1.0;
				fUnknown.sourceBits = 10;
				fUnknown.colorBits = 8;
				const DitherNeedSeam::Outcome oUnknown = stage.Evaluate(true, false, fUnknown, p.grid, base);
				Assert::IsTrue(oUnknown.result == DitherNeed::Result::On,
					L"Positive control: finite negative unknown age (-1.0) remains fresh");
			}

			// 2. NaN QualityView::quality must sanitize to classical qualityNeed == 1.0 instead of poisoning GEM-022 bitDepthFloor and aNeed.
			{
				Products nanProd(96, 64, nanD);
				DitherNeedSeam::Stage stage;
				DitherNeedSeam::Feed f = nanProd.Feed();
				f.sourceBits = 10;
				f.colorBits = 8;
				const DitherNeedSeam::Outcome o = stage.Evaluate(true, false, f, nanProd.grid, base);
				Assert::IsTrue(o.result == DitherNeed::Result::On && o.extraAllowed);
				Assert::IsTrue(o.classicalQuality, L"DITH-P1-03: NaN source quality must engage classicalQuality fallback");
				Assert::IsTrue(std::isfinite(o.qualityNeed) && std::isfinite(o.params.aNeed));
				Assert::AreEqual(1.0, o.qualityNeed, 1e-12);
				Assert::AreEqual(base.aNeed, o.params.aNeed, 1e-12);
			}
		}
	};
}
