// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD v2 build item K (2026-11-29): the reference selector's GPU twin at K <= 3 (WARP only, Category GpuWarp) and chroma.
// Intent: the GPU engine picks the same references in the same slot order as the CPU engine for every policy, applies the
// per-band count and the neighbours-off-H rule in Pass 1 (gk = 0), processes a peak target without itself, and matches the
// CPU output within the TD v2 luma parity contract (1e-3, TdV2GpuWarpTests). Chroma: SameAsLuma takes the luma selector on
// the CPU chroma engine; the default (Peaks) is today's prev / next peak.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2RefSelector.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2RefSelectorGpuNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	constexpr int kW = 96;
	constexpr int kH = 64;
	constexpr int kCellPx = 16;
	constexpr int kCw = kW / kCellPx;
	constexpr int kCh = kH / kCellPx;
	constexpr double kLumaParityTol = 1e-3; // the TD v2 luma CPU/GPU parity contract (TdV2GpuWarpTests)
	constexpr double kChromaParityTol = 1e-2; // the TD v2 chroma CPU/GPU parity contract (TdV2FableEstimatorTests)

	// Chroma scene: 4:2:0 coded = delivered; quantised valley, low-error neighbours t-1, t+1, t+2 with still luma motion.
	struct ChromaScene
	{
		TdV2Plane valCb = Noisy(kW / 2, kH / 2, 11u, 3.0, 16.0, 512.0);
		TdV2Plane valCr = Noisy(kW / 2, kH / 2, 12u, 3.0, 16.0, 500.0);
		TdV2Plane rCb[3] = { Noisy(kW / 2, kH / 2, 13u, 0.5, 0.0, 512.0), Noisy(kW / 2, kH / 2, 14u, 0.5, 0.0, 512.0), Noisy(kW / 2, kH / 2, 17u, 0.5, 0.0, 512.0) };
		TdV2Plane rCr[3] = { Noisy(kW / 2, kH / 2, 15u, 0.5, 0.0, 500.0), Noisy(kW / 2, kH / 2, 16u, 0.5, 0.0, 500.0), Noisy(kW / 2, kH / 2, 18u, 0.5, 0.0, 500.0) };
		CellMotionField still = CellMotionField::Uniform(kCw, kCh, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	};

	static ChromaProcessInput ChromaInput(const ChromaScene& sc, int nNeighbours)
	{
		ChromaProcessInput in;
		in.seq = 10u;
		in.deliveredFormat = DeliveredChromaFormat::Yuv420;
		in.codedSubsampling = ChromaSubsampling::Yuv420;
		in.gridStatus = ChromaGridStatus::Identified;
		in.lumaW = kW;
		in.lumaH = kH;
		in.receivedCb = sc.valCb;
		in.receivedCr = sc.valCr;
		in.hasCleanSplit = true;
		in.cleanCb = sc.valCb;
		in.cleanCr = sc.valCr;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 16.0;
		const RefSide sides[3] = { RefSide::Past, RefSide::Future, RefSide::Future };
		const int spans[3] = { 1, 1, 2 };
		for (int i = 0; i < nNeighbours && i < 3; ++i)
		{
			ChromaProcessInput::ChromaNeighbourInput nb;
			nb.ref.cleanCb = &sc.rCb[i];
			nb.ref.cleanCr = &sc.rCr[i];
			nb.ref.lumaMotion = &sc.still;
			nb.ref.frameSpan = spans[i];
			nb.side = sides[i];
			in.neighbours.push_back(nb);
		}
		return in;
	}

	static std::wstring Msg(const char* fmt, ...)
	{
		char buf[1024];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h || a.Empty())
			return std::numeric_limits<double>::infinity();
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
		{
			const double d = a.v[i] - b.v[i];
			if (!std::isfinite(d))
				return std::numeric_limits<double>::infinity();
			m = (std::max)(m, std::fabs(d));
		}
		return m;
	}

	static double Texture(double x, double y)
	{
		return 512.0 + 120.0 * std::sin(2.0 * kPi * x / 23.0) * std::cos(2.0 * kPi * y / 17.0) +
		       60.0 * std::sin(2.0 * kPi * (x + y) / 11.0) + 25.0 * std::cos(2.0 * kPi * (x - 2.0 * y) / 5.0);
	}
	static TdV2Plane Noisy(int w, int h, uint32_t seed, double amp, double quant, double offset = 0.0)
	{
		TdV2Plane p(w, h, 0.0);
		uint32_t s = 2654435761u * (seed + 17u);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				s = s * 1664525u + 1013904223u;
				const double u = (static_cast<double>(s >> 8) / 16777216.0) * 2.0 - 1.0;
				const double m = Texture(x, y) * (offset != 0.0 ? 0.25 : 1.0) + offset;
				const double base = quant > 0.0 ? quant * std::round(m / quant) : m;
				p.at(x, y) = base + amp * u;
			}
		return p;
	}

	struct Scene
	{
		TdV2Plane valley = Noisy(kW, kH, 1u, 3.0, 16.0);
		TdV2Plane ref[4] = { Noisy(kW, kH, 2u, 0.5, 0.0), Noisy(kW, kH, 3u, 0.5, 0.0), Noisy(kW, kH, 4u, 0.5, 0.0), Noisy(kW, kH, 5u, 0.5, 0.0) };
		CellMotionField still = CellMotionField::Uniform(kCw, kCh, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	};

	static Config SceneConfig()
	{
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.pixelBoundKappa = 2.5;
		return cfg;
	}

	static FrameProcessInput SceneInput(const Scene& sc, uint64_t seq = 10u)
	{
		FrameProcessInput in;
		in.seq = seq;
		in.receivedY = sc.valley;
		in.hasCleanSplit = true;
		in.cleanY = sc.valley;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 16.0;
		return in;
	}
	static void SetRef(ReferenceInput& r, const TdV2Plane& p, const CellMotionField& mf, int span, uint64_t seq = ReferenceInput::kUnknownRefSeq)
	{
		r.cleanPlane = &p;
		r.motion = &mf;
		r.frameSpan = span;
		r.sourceSeq = seq;
	}
	static void AddNb(FrameProcessInput& in, const TdV2Plane& p, const CellMotionField& mf, RefSide side, int span)
	{
		FrameProcessInput::NeighbourInput nb;
		SetRef(nb.ref, p, mf, span);
		nb.side = side;
		in.neighbours.push_back(nb);
	}

	struct WarpCtx
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		WarpCtx()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log, L"pl_log_create failed");
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.force_software = true;
			dp.allow_software = true;
			d3d11 = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			gpu = d3d11->gpu;
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
		}
		~WarpCtx()
		{
			if (dispatch != nullptr)
				pl_dispatch_destroy(&dispatch);
			if (d3d11 != nullptr)
				pl_d3d11_destroy(&d3d11);
			if (log != nullptr)
				pl_log_destroy(&log);
		}
		WarpCtx(const WarpCtx&) = delete;
		WarpCtx& operator=(const WarpCtx&) = delete;
	};

	struct LumaGpuGuard
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine engine;
		LumaGpuGuard(pl_gpu g, const Config& cfg) : gpu(g), engine(cfg) {}
		~LumaGpuGuard() { engine.Release(gpu); }
		LumaGpuGuard(const LumaGpuGuard&) = delete;
		LumaGpuGuard& operator=(const LumaGpuGuard&) = delete;
	};

	// One CPU / GPU parity case: same input, same Config; counters, stand-ins and the output agree (slot order via the output).
	static void AssertParity(WarpCtx& ctx, const Config& cfg, const FrameProcessInput& in, const char* label)
	{
		TdV2ReferenceEngine cpuEng(cfg);
		LumaGpuGuard g(ctx.gpu, cfg);
		StandInRegistry cpuSi, gpuSi;
		const FrameProcessResult cpu = cpuEng.ProcessFrame(in, &cpuSi);
		const GpuProcessResult gpu = g.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);
		Assert::AreEqual(cpu.activeRefCount, gpu.activeRefCount, Msg("%s: activeRefCount", label).c_str());
		Assert::AreEqual(cpu.selectorPicked, gpu.selectorPicked, Msg("%s: selectorPicked", label).c_str());
		Assert::AreEqual(cpu.bandMaskedRefSlots, gpu.bandMaskedRefSlots, Msg("%s: bandMaskedRefSlots", label).c_str());
		Assert::AreEqual(cpu.selfRefsRejected, gpu.selfRefsRejected, Msg("%s: selfRefsRejected", label).c_str());
		Assert::AreEqual(cpu.peakTargetFrame, gpu.peakTargetFrame, Msg("%s: peakTargetFrame", label).c_str());
		for (StandInKind kind : { StandInKind::RefSelectorActive, StandInKind::RefSelectorCandidateSkipped, StandInKind::BandRefCountActive,
		                          StandInKind::PeakTargetFrame, StandInKind::TierSteppedDown })
			Assert::AreEqual(cpuSi.IsActive(kind), gpuSi.IsActive(kind), Msg("%s: stand-in %d parity", label, static_cast<int>(kind)).c_str());
		const double d = MaxAbsDiff(cpu.outputY, gpu.outputY);
		Assert::IsTrue(d <= kLumaParityTol, Msg("%s: CPU / GPU output max |diff| %.6f > %.0e", label, d, kLumaParityTol).c_str());
		Assert::IsTrue(MaxAbsDiff(cpu.outputY, in.receivedY) > 0.0 || cpu.activeRefCount == 0, Msg("%s: imports", label).c_str());
	}
}

TEST_CLASS(TdV2RefSelectorGpuTests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(RefSelGpu_PoliciesMatchCpuAtK3)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(RefSelGpu_PoliciesMatchCpuAtK3)
	{
		using namespace TdV2RefSelectorGpuNs;
		WarpCtx ctx;
		const Scene sc;
		{
			// Peaks4 at K3: prev, next, next 2 (no prev peak 2)
			FrameProcessInput in = SceneInput(sc);
			SetRef(in.prevPeak, sc.ref[0], sc.still, 2);
			SetRef(in.nextPeak, sc.ref[1], sc.still, 2);
			SetRef(in.nextPeak2, sc.ref[2], sc.still, 4);
			in.usableLeadE = 4;
			Config cfg = SceneConfig();
			cfg.refSelectorPolicy = RefSelectorPolicy::Peaks4;
			AssertParity(ctx, cfg, in, "Peaks4");
		}
		{
			FrameProcessInput in = SceneInput(sc);
			AddNb(in, sc.ref[0], sc.still, RefSide::Past, 1);
			AddNb(in, sc.ref[1], sc.still, RefSide::Future, 1);
			Config cfg = SceneConfig();
			cfg.refSelectorPolicy = RefSelectorPolicy::Neighbours2;
			AssertParity(ctx, cfg, in, "Neighbours2");
		}
		{
			FrameProcessInput in = SceneInput(sc);
			SetRef(in.prevPeak, sc.ref[2], sc.still, 3);
			AddNb(in, sc.ref[0], sc.still, RefSide::Past, 1);
			AddNb(in, sc.ref[1], sc.still, RefSide::Future, 1);
			Config cfg = SceneConfig();
			cfg.refSelectorPolicy = RefSelectorPolicy::Mix3; // next peak missing -> prev peak, visible
			AssertParity(ctx, cfg, in, "Mix3");
		}
		{
			FrameProcessInput in = SceneInput(sc);
			AddNb(in, sc.ref[0], sc.still, RefSide::Past, 1);
			AddNb(in, sc.ref[1], sc.still, RefSide::Future, 1);
			AddNb(in, sc.ref[2], sc.still, RefSide::Future, 2);
			Config cfg = SceneConfig();
			cfg.refSelectorPolicy = RefSelectorPolicy::Adj4; // t-2 missing: K3
			AssertParity(ctx, cfg, in, "Adj4");
		}
		{
			FrameProcessInput in = SceneInput(sc);
			SetRef(in.prevPeak, sc.ref[0], sc.still, 1); // prev peak == t-1 (de-duplicated)
			AddNb(in, sc.ref[0], sc.still, RefSide::Past, 1);
			AddNb(in, sc.ref[1], sc.still, RefSide::Future, 1);
			AddNb(in, sc.ref[2], sc.still, RefSide::Future, 2);
			Config cfg = SceneConfig();
			cfg.refSelectorPolicy = RefSelectorPolicy::Mix4;
			AssertParity(ctx, cfg, in, "Mix4");
		}
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(RefSelGpu_BandCountNeighboursOffHAndPeakTargetMatchCpu)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(RefSelGpu_BandCountNeighboursOffHAndPeakTargetMatchCpu)
	{
		using namespace TdV2RefSelectorGpuNs;
		WarpCtx ctx;
		const Scene sc;
		FrameProcessInput in = SceneInput(sc);
		SetRef(in.prevPeak, sc.ref[2], sc.still, 2);
		AddNb(in, sc.ref[0], sc.still, RefSide::Past, 1);
		AddNb(in, sc.ref[1], sc.still, RefSide::Future, 1);
		{
			Config cfg = SceneConfig();
			cfg.refSelectorPolicy = RefSelectorPolicy::Mix3;
			cfg.neighboursOffHBand = true;
			AssertParity(ctx, cfg, in, "Mix3 neighbours off H");
		}
		{
			Config cfg = SceneConfig();
			cfg.refSelectorPolicy = RefSelectorPolicy::Mix3;
			cfg.bandRefCount[0] = 2; cfg.bandRefCount[1] = 2; cfg.bandRefCount[2] = 1;
			AssertParity(ctx, cfg, in, "Mix3 bandRefCount 221");
		}
		{
			Config cfg = SceneConfig();
			cfg.bandRefCount[2] = 1; // Peaks policy, today's slot order
			FrameProcessInput pk = SceneInput(sc);
			SetRef(pk.prevPeak, sc.ref[0], sc.still, 2);
			SetRef(pk.nextPeak, sc.ref[1], sc.still, 2);
			AssertParity(ctx, cfg, pk, "Peaks bandRefCount 441");
		}
		{
			Config cfg = SceneConfig();
			cfg.processPeakFrames = true;
			cfg.enableRoleAdaptiveK = true;
			FrameProcessInput pk = SceneInput(sc, 20u);
			pk.isConfirmedPeak = true;
			pk.frameRole = QualityPattern::FrameRole::Peak;
			SetRef(pk.prevPeak, sc.ref[0], sc.still, 4, 16u);
			SetRef(pk.nextPeak, sc.ref[1], sc.still, 4, 24u);
			SetRef(pk.prevPeak2, sc.ref[2], sc.still, 1, 20u); // the frame itself
			AssertParity(ctx, cfg, pk, "peak target");
		}
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(RefSelGpu_PeaksDefaultsUnchangedWithNewInputs)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(RefSelGpu_PeaksDefaultsUnchangedWithNewInputs)
	{
		using namespace TdV2RefSelectorGpuNs;
		WarpCtx ctx;
		const Scene sc;
		FrameProcessInput base = SceneInput(sc);
		SetRef(base.prevPeak, sc.ref[0], sc.still, 1);
		SetRef(base.nextPeak, sc.ref[1], sc.still, 1);
		FrameProcessInput ext = base;
		SetRef(ext.nextPeak2, sc.ref[2], sc.still, 3);
		AddNb(ext, sc.ref[3], sc.still, RefSide::Past, 2);
		const Config cfg = SceneConfig();
		LumaGpuGuard g0(ctx.gpu, cfg), g1(ctx.gpu, cfg);
		const GpuProcessResult r0 = g0.engine.ProcessFrame(ctx.gpu, ctx.dispatch, base, nullptr, nullptr);
		const GpuProcessResult r1 = g1.engine.ProcessFrame(ctx.gpu, ctx.dispatch, ext, nullptr, nullptr);
		Assert::IsTrue(r0.outputY.v == r1.outputY.v, L"GPU Peaks: the new inputs are not read (byte-identical)");
		AssertParity(ctx, cfg, ext, "Peaks defaults");
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(RefSelChromaGpu_SameAsLumaMatchesCpu)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(RefSelChromaGpu_SameAsLumaMatchesCpu)
	{
		using namespace TdV2RefSelectorGpuNs;
		WarpCtx ctx;
		const ChromaScene sc;
		struct Case { RefSelectorPolicy policy; int n; const char* label; };
		const Case cases[] = { { RefSelectorPolicy::Neighbours2, 2, "chroma Neighbours2 K2" }, { RefSelectorPolicy::Adj4, 3, "chroma Adj4 K3" } };
		for (const Case& cs : cases)
		{
			Config cfg = SceneConfig();
			cfg.refSelectorPolicy = cs.policy;
			cfg.chromaRefSelectorPolicy = ChromaRefSelectorPolicy::SameAsLuma;
			const ChromaProcessInput in = ChromaInput(sc, cs.n);
			TdV2ChromaEngine cpuEng(cfg);
			StandInRegistry cpuSi, gpuSi;
			const ChromaProcessResult cpu = cpuEng.ProcessFrame(in, &cpuSi);
			TdV2ChromaGpuEngine gpuEng(cfg);
			const ChromaGpuProcessResult gpu = gpuEng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);
			gpuEng.Release(ctx.gpu);
			Assert::IsTrue(gpu.succeeded, Msg("%s: GPU chroma failed", cs.label).c_str());
			Assert::AreEqual(cpu.activeRefCount, gpu.activeRefCount, Msg("%s: activeRefCount", cs.label).c_str());
			Assert::AreEqual(static_cast<size_t>(cs.n), cpu.activeRefCount, Msg("%s: the selected neighbours", cs.label).c_str());
			for (StandInKind kind : { StandInKind::RefSelectorActive, StandInKind::RefSelectorCandidateSkipped })
				Assert::AreEqual(cpuSi.IsActive(kind), gpuSi.IsActive(kind), Msg("%s: stand-in %d parity", cs.label, static_cast<int>(kind)).c_str());
			const double dCb = MaxAbsDiff(cpu.codedDeltaCb, gpu.codedDeltaCb);
			const double dCr = MaxAbsDiff(cpu.codedDeltaCr, gpu.codedDeltaCr);
			Assert::IsTrue(dCb <= kChromaParityTol && dCr <= kChromaParityTol,
				Msg("%s: coded delta |GPU-CPU| Cb %.6f Cr %.6f (tol %.0e)", cs.label, dCb, dCr, kChromaParityTol).c_str());
		}
	}

	TEST_METHOD(RefSelChroma_SameAsLumaTakesTheLumaSelector)
	{
		using namespace TdV2RefSelectorGpuNs;
		const int cW = kW / 2, cH = kH / 2;
		const TdV2Plane valCb = Noisy(cW, cH, 11u, 3.0, 16.0, 512.0), valCr = Noisy(cW, cH, 12u, 3.0, 16.0, 500.0);
		const TdV2Plane rCb[2] = { Noisy(cW, cH, 13u, 0.5, 0.0, 512.0), Noisy(cW, cH, 14u, 0.5, 0.0, 512.0) };
		const TdV2Plane rCr[2] = { Noisy(cW, cH, 15u, 0.5, 0.0, 500.0), Noisy(cW, cH, 16u, 0.5, 0.0, 500.0) };
		const CellMotionField still = CellMotionField::Uniform(kCw, kCh, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		auto build = [&]() -> ChromaProcessInput
		{
			ChromaProcessInput in;
			in.seq = 10u;
			in.deliveredFormat = DeliveredChromaFormat::Yuv420;
			in.codedSubsampling = ChromaSubsampling::Yuv420;
			in.gridStatus = ChromaGridStatus::Identified;
			in.lumaW = kW;
			in.lumaH = kH;
			in.receivedCb = valCb;
			in.receivedCr = valCr;
			in.hasCleanSplit = true;
			in.cleanCb = valCb;
			in.cleanCr = valCr;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 16.0;
			for (int i = 0; i < 2; ++i)
			{
				ChromaProcessInput::ChromaNeighbourInput nb;
				nb.ref.cleanCb = &rCb[i];
				nb.ref.cleanCr = &rCr[i];
				nb.ref.lumaMotion = &still;
				nb.ref.frameSpan = 1;
				nb.side = (i == 0) ? RefSide::Past : RefSide::Future;
				in.neighbours.push_back(nb);
			}
			return in;
		};
		Config cfg = SceneConfig();
		cfg.refSelectorPolicy = RefSelectorPolicy::Neighbours2;
		{
			TdV2ChromaEngine eng(cfg); // chroma default = Peaks: neighbours are not read
			StandInRegistry si;
			const ChromaProcessResult r = eng.ProcessFrame(build(), &si);
			Assert::AreEqual(static_cast<size_t>(0), r.activeRefCount, L"chroma Peaks (default): no peaks supplied -> no refs");
			Assert::IsFalse(si.IsActive(StandInKind::RefSelectorActive));
		}
		{
			Config c2 = cfg;
			c2.chromaRefSelectorPolicy = ChromaRefSelectorPolicy::SameAsLuma;
			TdV2ChromaEngine eng(c2);
			StandInRegistry si;
			const ChromaProcessResult r = eng.ProcessFrame(build(), &si);
			Assert::AreEqual(static_cast<size_t>(2), r.activeRefCount, L"chroma SameAsLuma: t-1, t+1");
			Assert::IsTrue(si.IsActive(StandInKind::RefSelectorActive));
		}
	}
};
}
