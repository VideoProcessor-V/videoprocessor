// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 - Carbon Pass-5 audit HIGH-1..HIGH-4 red-green regression tests
// (C:\dev\gemini-handoff\reviews\2026-11-28_td-pass5-carbon-audit.md):
//   HIGH-1  The chroma CPU engine must fail closed on a non-finite or non-positive per-cell step scale, exactly like the
//           chroma GPU engine and the luma engine (cell flagged non-finite, visible NonFiniteClosure, zero weights and
//           bound), and Branch A must scale its A2 c and own-error bound by the cell step scale squared like the GPU.
//   HIGH-2  Luma GPU Pass 4 must keep the Lever-3 ownGrain projection when TD_CELL_PX > 16 while the smooth Layer-4
//           guard is deferred to Pass 4B (the CPU applies it for every cell size).
//   HIGH-3  On an unidentified chroma grid (coarse band only) there is no M band for the bi-prediction alignment gate,
//           so the chroma GPU must keep the classical A3 c of the CPU Branch A instead of lifting c by bi-prediction.
//   HIGH-4  Lever 3 must abstain on cells too small for its 3-sigma..6-sigma correlation test (partial active-rect
//           border cells), so the frame's own grain stays bit-exact there.
// GPU tests run on D3D11 WARP (software adapter), the same fixture as the other TD v2 GPU suites.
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
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2Pass5HighFixNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	// Parity contracts already used by the TD v2 suites: chroma 1e-2 code (TdV2Sota3ChromaGpuTests Branch A/B),
	// luma 1e-3 code (TdV2GpuWarpTests kGpuCpuParityTol).
	constexpr double kChromaParityTol = 1e-2;
	constexpr double kLumaParityTol = 1e-3;
	// FP64 CPU identity outputY == outputClean + ownGrain holds to rounding when nothing touches the own grain.
	constexpr double kCpuOwnGrainTol = 1e-9;
	// Per-cell step scales that are non-finite or non-positive; each must close its cell.
	static const double kBadStepScales[4] = {
		std::numeric_limits<double>::quiet_NaN(), 0.0, -1.0, std::numeric_limits<double>::infinity()
	};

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

	struct ChromaGpuGuard
	{
		pl_gpu gpu = nullptr;
		TdV2ChromaGpuEngine engine;

		ChromaGpuGuard(pl_gpu g, const Config& cfg) : gpu(g), engine(cfg) {}
		~ChromaGpuGuard() { engine.Release(gpu); }

		ChromaGpuGuard(const ChromaGpuGuard&) = delete;
		ChromaGpuGuard& operator=(const ChromaGpuGuard&) = delete;
	};

	static std::wstring Msg(const char* fmt, ...)
	{
		char buf[768];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	// Max |a - b| over r; +inf on a size mismatch or a non-finite sample (never hides a NaN).
	static double MaxAbsDiffRect(const TdV2Plane& a, const TdV2Plane& b, const ActiveRect& r)
	{
		if (a.w != b.w || a.h != b.h || a.Empty())
			return std::numeric_limits<double>::infinity();
		double m = 0.0;
		for (int y = r.y0; y < r.y1; ++y)
		{
			for (int x = r.x0; x < r.x1; ++x)
			{
				const double d = a.at(x, y) - b.at(x, y);
				if (!std::isfinite(d))
					return std::numeric_limits<double>::infinity();
				m = (std::max)(m, std::fabs(d));
			}
		}
		return m;
	}

	static double MaxAbsRect(const TdV2Plane& p, const ActiveRect& r)
	{
		if (p.Empty())
			return std::numeric_limits<double>::infinity();
		double m = 0.0;
		for (int y = r.y0; y < r.y1; ++y)
		{
			for (int x = r.x0; x < r.x1; ++x)
			{
				const double v = p.at(x, y);
				if (!std::isfinite(v))
					return std::numeric_limits<double>::infinity();
				m = (std::max)(m, std::fabs(v));
			}
		}
		return m;
	}

	// ---- Chroma scenes ----

	// Unidentified-grid (Branch A) scene on a delivered 4:4:4 grid of 96x96 (6x6 cells of 16 px):
	//   current   = smooth master + a low-frequency ramp error q (the coarse-band error that Branch A repairs),
	//   references = master + a constant offset + independent white noise (sigma 2 codes, so the pair is never collinear).
	// Zero offsets give two consistent references (cross moment E[e_p e_n] = E[q^2] > 0); opposite offsets of 9 codes
	// give anti-correlated reference errors (E[e_p e_n] = E[q^2] - 81 < 0), the bi-prediction signature.
	struct CoarseChromaScene
	{
		int lumaW = 96;
		int lumaH = 96;
		TdV2Plane curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		CellMotionField still;
	};

	static void BuildCoarseScene(CoarseChromaScene& s, double prevOffCb, double nextOffCb, double prevOffCr, double nextOffCr, uint32_t seed)
	{
		const int w = s.lumaW;
		const int h = s.lumaH;
		s.curCb = TdV2Plane(w, h, 512.0);
		s.curCr = TdV2Plane(w, h, 512.0);
		s.prevCb = TdV2Plane(w, h, 512.0);
		s.prevCr = TdV2Plane(w, h, 512.0);
		s.nextCb = TdV2Plane(w, h, 512.0);
		s.nextCr = TdV2Plane(w, h, 512.0);
		const double cxm = 0.5 * static_cast<double>(w - 1);
		const double cym = 0.5 * static_cast<double>(h - 1);
		std::mt19937 rP(seed);
		std::mt19937 rN(seed + 1u);
		std::normal_distribution<double> nd(0.0, 2.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double fx = (static_cast<double>(x) - cxm) / cxm;
				const double fy = (static_cast<double>(y) - cym) / cym;
				const double mCb = 512.0 + 0.40 * static_cast<double>(x) - 0.30 * static_cast<double>(y);
				const double mCr = 512.0 - 0.35 * static_cast<double>(x) + 0.25 * static_cast<double>(y);
				s.curCb.at(x, y) = mCb + 3.0 * fx + 2.0 * fy;
				s.curCr.at(x, y) = mCr - 2.5 * fx + 1.5 * fy;
				s.prevCb.at(x, y) = mCb + prevOffCb + nd(rP);
				s.prevCr.at(x, y) = mCr + prevOffCr + nd(rP);
				s.nextCb.at(x, y) = mCb + nextOffCb + nd(rN);
				s.nextCr.at(x, y) = mCr + nextOffCr + nd(rN);
			}
		}
		s.still = CellMotionField::Uniform(w / kCanonicalBlockPx, h / kCanonicalBlockPx, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	}

	static ChromaProcessInput MakeCoarseInput(const CoarseChromaScene& s, uint64_t seq)
	{
		ChromaProcessInput in;
		in.seq = seq;
		in.lumaW = s.lumaW;
		in.lumaH = s.lumaH;
		in.deliveredFormat = DeliveredChromaFormat::Yuv444;
		in.codedSubsampling = ChromaSubsampling::Yuv420; // ignored on an unidentified grid (coarse band on the delivered grid)
		in.gridStatus = ChromaGridStatus::Unidentified;
		in.siting = SitingSpec::Left();
		in.matrix = YCbCrMatrixSpec::Bt709();
		in.activeRect = ActiveRect::Full(s.lumaW, s.lumaH);
		in.receivedCb = s.curCb;
		in.receivedCr = s.curCr;
		in.hasCleanSplit = true;
		in.cleanCb = s.curCb;
		in.cleanCr = s.curCr;
		in.prevPeak = { &s.prevCb, &s.prevCr, &s.still, false };
		in.nextPeak = { &s.nextCb, &s.nextCr, &s.still, false };
		in.hasStepPrior = true;
		in.estimatedStepDelta = 24.0;
		in.deadZonePhi = kDeadZonePhiInter;
		in.zeroCoeffFraction = 0.35;
		return in;
	}

	// Identified-grid (Branch B) native 4:2:0 scene, 64x64 luma (4x4 cells, 8x8 coded px per cell): the current frame lost
	// 75% of a periodic chroma pattern that both (noisy) peaks still carry.
	struct CodedChromaScene
	{
		int lumaW = 64;
		int lumaH = 64;
		TdV2Plane curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		CellMotionField still;
	};

	static void BuildCodedScene(CodedChromaScene& s, uint32_t seed)
	{
		const int cW = s.lumaW / 2;
		const int cH = s.lumaH / 2;
		s.curCb = TdV2Plane(cW, cH, 512.0);
		s.curCr = TdV2Plane(cW, cH, 512.0);
		s.prevCb = TdV2Plane(cW, cH, 512.0);
		s.prevCr = TdV2Plane(cW, cH, 512.0);
		s.nextCb = TdV2Plane(cW, cH, 512.0);
		s.nextCr = TdV2Plane(cW, cH, 512.0);
		std::mt19937 rP(seed);
		std::mt19937 rN(seed + 1u);
		std::normal_distribution<double> nd(0.0, 0.35);
		for (int y = 0; y < cH; ++y)
		{
			for (int x = 0; x < cW; ++x)
			{
				const double sv = 20.0 * std::sin(2.0 * kPi * (static_cast<double>(x) / 5.0 + static_cast<double>(y) / 6.0) + 0.4);
				s.curCb.at(x, y) = 512.0 + 0.25 * sv;
				s.curCr.at(x, y) = 512.0 - 0.25 * sv;
				s.prevCb.at(x, y) = 512.0 + sv + nd(rP);
				s.prevCr.at(x, y) = 512.0 - sv + nd(rP);
				s.nextCb.at(x, y) = 512.0 + sv + nd(rN);
				s.nextCr.at(x, y) = 512.0 - sv + nd(rN);
			}
		}
		s.still = CellMotionField::Uniform(s.lumaW / kCanonicalBlockPx, s.lumaH / kCanonicalBlockPx, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	}

	static ChromaProcessInput MakeCodedInput(const CodedChromaScene& s, uint64_t seq)
	{
		ChromaProcessInput in;
		in.seq = seq;
		in.lumaW = s.lumaW;
		in.lumaH = s.lumaH;
		in.deliveredFormat = DeliveredChromaFormat::Yuv420;
		in.codedSubsampling = ChromaSubsampling::Yuv420;
		in.gridStatus = ChromaGridStatus::Identified;
		in.siting = SitingSpec::Left();
		in.matrix = YCbCrMatrixSpec::Bt709();
		in.activeRect = ActiveRect::Full(s.lumaW, s.lumaH);
		in.receivedCb = s.curCb;
		in.receivedCr = s.curCr;
		in.hasCleanSplit = true;
		in.cleanCb = s.curCb;
		in.cleanCr = s.curCr;
		in.prevPeak = { &s.prevCb, &s.prevCr, &s.still, false };
		in.nextPeak = { &s.nextCb, &s.nextCr, &s.still, false };
		in.hasStepPrior = true;
		in.estimatedStepDelta = 36.0;
		in.deadZonePhi = kDeadZonePhiInter;
		in.zeroCoeffFraction = 0.35;
		return in;
	}

	// Delivered-grid pixel rect of luma cell (cx, cy) for a chroma grid subsampled by (subX, subY) (Left siting, 16-px cells).
	static ActiveRect ChromaCellRect(int cx, int cy, int subX, int subY)
	{
		const int px = kCanonicalBlockPx / subX;
		const int py = kCanonicalBlockPx / subY;
		return ActiveRect{ cx * px, cy * py, (cx + 1) * px, (cy + 1) * py };
	}

	// ---- Luma Lever-3 scenes ----

	// Grain-free clean = smooth L/M structure. Both peaks additionally carry a fine checkerboard detail P (H band) that the
	// current clean lacks, so TD restores it (delta ~ w * P).
	//   coherentOwnGrain == true : ownGrain == P (the single-frame split stripped real detail into ownGrain - the Lever-3 premise).
	//   coherentOwnGrain == false: ownGrain is pure white film grain (sigma 2 codes, seeded, independent of the scene).
	// Pixels outside `active` are flat bars (64 codes) on every plane.
	struct LumaScene
	{
		int w = 0;
		int h = 0;
		ActiveRect active;
		TdV2Plane clean, ownGrain, received, prevClean, nextClean;
		CellMotionField still;
	};

	static void BuildLumaScene(LumaScene& s, int w, int h, const ActiveRect& active, int cellPx, bool coherentOwnGrain, uint32_t grainSeed)
	{
		s.w = w;
		s.h = h;
		s.active = active;
		s.clean = TdV2Plane(w, h, 64.0);
		s.ownGrain = TdV2Plane(w, h, 0.0);
		s.received = TdV2Plane(w, h, 64.0);
		s.prevClean = TdV2Plane(w, h, 64.0);
		s.nextClean = TdV2Plane(w, h, 64.0);
		std::mt19937 rP(5101u);
		std::mt19937 rN(5113u);
		std::mt19937 rG(7001u + grainSeed);
		std::normal_distribution<double> refNoise(0.0, 0.5);
		std::normal_distribution<double> grain(0.0, 2.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				if (x < active.x0 || x >= active.x1 || y < active.y0 || y >= active.y1)
					continue;
				const double fx = static_cast<double>(x);
				const double fy = static_cast<double>(y);
				const double base = 480.0 + 40.0 * std::sin(2.0 * kPi * fx / 29.0) * std::cos(2.0 * kPi * fy / 23.0)
				                  + 15.0 * std::sin(2.0 * kPi * (fx / 9.0 + fy / 11.0));
				const double detail = (((x + y) & 1) != 0) ? -8.0 : 8.0;
				s.clean.at(x, y) = base;
				s.prevClean.at(x, y) = base + detail + refNoise(rP);
				s.nextClean.at(x, y) = base + detail + refNoise(rN);
				s.ownGrain.at(x, y) = coherentOwnGrain ? detail : grain(rG);
				s.received.at(x, y) = base + s.ownGrain.at(x, y);
			}
		}
		s.still = CellMotionField::Uniform((w + cellPx - 1) / cellPx, (h + cellPx - 1) / cellPx, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	}

	static FrameProcessInput MakeLumaInput(const LumaScene& s, uint64_t seq)
	{
		FrameProcessInput in;
		in.seq = seq;
		in.receivedY = s.received;
		in.hasCleanSplit = true;
		in.cleanY = s.clean;
		in.activeRect = s.active;
		in.prevPeak.cleanPlane = &s.prevClean;
		in.prevPeak.motion = &s.still;
		in.nextPeak.cleanPlane = &s.nextClean;
		in.nextPeak.motion = &s.still;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 24.0;
		in.deadZonePhi = kDeadZonePhiInter;
		in.zeroCoeffFraction = 0.35;
		return in;
	}

	// Reference preset in Mode::On at `cellPx` (long anchor off, as in the TdV2GpuWarpTests luma fixture).
	static Config LumaConfig(int cellPx)
	{
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.cellPx = cellPx;
		cfg.grainCellPx = cellPx;
		cfg.enableLongAnchor = false;
		return cfg;
	}

	// The engine's own-grain plane, computed exactly as TdV2ReferenceEngine does (receivedY - cleanY).
	static TdV2Plane EngineOwnGrain(const FrameProcessInput& in)
	{
		TdV2Plane og(in.receivedY.w, in.receivedY.h, 0.0);
		for (size_t i = 0; i < og.v.size(); ++i)
			og.v[i] = in.receivedY.v[i] - in.cleanY.v[i];
		return og;
	}

	// Max |outputY - (outputClean + ownGrain)| over the active pixels of the cells selected by `pick`:
	// zero when nothing removed or added own grain (no Lever-3 projection and no Layer-4 add-back).
	template <typename Pick>
	static double MaxOwnGrainDeviation(const TdV2Plane& outY, const TdV2Plane& outClean, const TdV2Plane& og,
	                                   const ActiveRect& active, int cellPx, int cellsW, Pick pick)
	{
		double m = 0.0;
		for (int y = active.y0; y < active.y1; ++y)
		{
			for (int x = active.x0; x < active.x1; ++x)
			{
				const int cx = (std::min)(cellsW - 1, x / cellPx);
				const int cy = y / cellPx;
				if (!pick(cx, cy))
					continue;
				const double d = outY.at(x, y) - (outClean.at(x, y) + og.at(x, y));
				if (!std::isfinite(d))
					return std::numeric_limits<double>::infinity();
				m = (std::max)(m, std::fabs(d));
			}
		}
		return m;
	}

	template <typename Pick>
	static double MaxDeltaInCells(const TdV2Plane& outClean, const TdV2Plane& clean, const ActiveRect& active, int cellPx, int cellsW, Pick pick)
	{
		double m = 0.0;
		for (int y = active.y0; y < active.y1; ++y)
		{
			for (int x = active.x0; x < active.x1; ++x)
			{
				const int cx = (std::min)(cellsW - 1, x / cellPx);
				const int cy = y / cellPx;
				if (pick(cx, cy))
					m = (std::max)(m, std::fabs(outClean.at(x, y) - clean.at(x, y)));
			}
		}
		return m;
	}

	TEST_CLASS(TdV2Pass5HighFixTests)
	{
	public:
		// =====================================================================================
		// HIGH-1 (CPU): non-finite / non-positive cellStepScale fails closed on Branch A
		// =====================================================================================
		TEST_METHOD(Pass5High1ChromaCpuBadCellStepScaleFailsClosedBranchA)
		{
			const Config cfg = MakePreset(Preset::Reference, Mode::On);
			const double* badVals = kBadStepScales;

			// ---- Branch A: unidentified grid, delivered 4:4:4 (6x6 cells) ----
			{
				CoarseChromaScene s;
				BuildCoarseScene(s, 0.0, 0.0, 0.0, 0.0, 9601u);
				ChromaProcessInput inCtl = MakeCoarseInput(s, 7001);
				inCtl.cellStepScale.assign(36u, 1.0);
				ChromaProcessInput inBad = inCtl;
				inBad.seq = 7002;
				const int badCells[4] = { 7, 8, 14, 27 };
				for (int i = 0; i < 4; ++i)
					inBad.cellStepScale[static_cast<size_t>(badCells[i])] = badVals[i];

				TdV2ChromaEngine engCtl(cfg);
				TdV2ChromaEngine engBad(cfg);
				StandInRegistry siCtl, siBad;
				const ChromaProcessResult rCtl = engCtl.ProcessFrame(inCtl, &siCtl);
				const ChromaProcessResult rBad = engBad.ProcessFrame(inBad, &siBad);

				Assert::IsTrue(rCtl.coarseBandOnly && rBad.coarseBandOnly, L"Branch A: unidentified grid must run coarse band only");
				Assert::IsTrue(rCtl.nonFiniteCells == 0u && !siCtl.IsActive(StandInKind::NonFiniteClosure),
					Msg("Branch A control (all step scales 1.0) must be clean: nonFiniteCells=%zu", rCtl.nonFiniteCells).c_str());

				double ctlMin = std::numeric_limits<double>::infinity();
				double badMax = 0.0;
				for (int i = 0; i < 4; ++i)
				{
					const ActiveRect r = ChromaCellRect(badCells[i] % 6, badCells[i] / 6, 1, 1);
					ctlMin = (std::min)(ctlMin, (std::max)(MaxAbsRect(rCtl.deliveredDeltaCb, r), MaxAbsRect(rCtl.deliveredDeltaCr, r)));
					badMax = (std::max)(badMax, (std::max)(MaxAbsRect(rBad.deliveredDeltaCb, r), MaxAbsRect(rBad.deliveredDeltaCr, r)));
				}
				// Non-vacuity: with valid scales these four cells are repaired, so an open (1.0) fallback is visible.
				Assert::IsTrue(ctlMin > 0.05, Msg("Branch A control must modify every probed cell (min max|delta|=%.4f)", ctlMin).c_str());

				Assert::IsTrue(rBad.nonFiniteCells == 4u && siBad.IsActive(StandInKind::NonFiniteClosure) && badMax == 0.0,
					Msg("Branch A bad step scales must fail closed like the GPU: nonFiniteCells=%zu (want 4) NonFiniteClosure=%d "
					    "max|delta| in bad cells=%.6f (want 0)",
					    rBad.nonFiniteCells, siBad.IsActive(StandInKind::NonFiniteClosure) ? 1 : 0, badMax).c_str());
			}
		}

		// =====================================================================================
		// HIGH-1 (CPU): non-finite / non-positive cellStepScale fails closed on Branch B
		// =====================================================================================
		TEST_METHOD(Pass5High1ChromaCpuBadCellStepScaleFailsClosedBranchB)
		{
			const Config cfg = MakePreset(Preset::Reference, Mode::On);
			const double* badVals = kBadStepScales;

			// ---- Branch B: identified native 4:2:0 (4x4 cells, 8x8 coded px per cell) ----
			{
				CodedChromaScene s;
				BuildCodedScene(s, 9621u);
				ChromaProcessInput inCtl = MakeCodedInput(s, 7011);
				inCtl.cellStepScale.assign(16u, 1.0);
				ChromaProcessInput inBad = inCtl;
				inBad.seq = 7012;
				const int badCells[4] = { 5, 6, 9, 10 };
				for (int i = 0; i < 4; ++i)
					inBad.cellStepScale[static_cast<size_t>(badCells[i])] = badVals[i];

				TdV2ChromaEngine engCtl(cfg);
				TdV2ChromaEngine engBad(cfg);
				StandInRegistry siCtl, siBad;
				const ChromaProcessResult rCtl = engCtl.ProcessFrame(inCtl, &siCtl);
				const ChromaProcessResult rBad = engBad.ProcessFrame(inBad, &siBad);

				Assert::IsFalse(rCtl.coarseBandOnly || rBad.coarseBandOnly, L"Branch B: identified grid must not run coarse-only");
				Assert::IsTrue(rCtl.nonFiniteCells == 0u && !siCtl.IsActive(StandInKind::NonFiniteClosure),
					Msg("Branch B control (all step scales 1.0) must be clean: nonFiniteCells=%zu", rCtl.nonFiniteCells).c_str());

				double ctlMin = std::numeric_limits<double>::infinity();
				double badMax = 0.0;
				for (int i = 0; i < 4; ++i)
				{
					const ActiveRect r = ChromaCellRect(badCells[i] % 4, badCells[i] / 4, 2, 2);
					ctlMin = (std::min)(ctlMin, (std::max)(MaxAbsRect(rCtl.deliveredDeltaCb, r), MaxAbsRect(rCtl.deliveredDeltaCr, r)));
					badMax = (std::max)(badMax, (std::max)(MaxAbsRect(rBad.deliveredDeltaCb, r), MaxAbsRect(rBad.deliveredDeltaCr, r)));
				}
				Assert::IsTrue(ctlMin > 0.05, Msg("Branch B control must modify every probed cell (min max|delta|=%.4f)", ctlMin).c_str());

				Assert::IsTrue(rBad.nonFiniteCells == 4u && siBad.IsActive(StandInKind::NonFiniteClosure) && badMax == 0.0,
					Msg("Branch B bad step scales must fail closed like the GPU: nonFiniteCells=%zu (want 4) NonFiniteClosure=%d "
					    "max|delta| in bad cells=%.6f (want 0)",
					    rBad.nonFiniteCells, siBad.IsActive(StandInKind::NonFiniteClosure) ? 1 : 0, badMax).c_str());
			}
		}

		// =====================================================================================
		// HIGH-1 (GPU parity): Branch A per-cell step scale (bad -> closed, small -> A2 c and bound scaled) matches the GPU
		// =====================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Pass5High1ChromaBranchAStepScaleMatchesGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Pass5High1ChromaBranchAStepScaleMatchesGpu)
		{
			WarpCtx ctx;
			const Config cfg = MakePreset(Preset::Reference, Mode::On);

			CoarseChromaScene s;
			BuildCoarseScene(s, 0.0, 0.0, 0.0, 0.0, 9611u);
			ChromaProcessInput in = MakeCoarseInput(s, 7101);
			in.cellStepScale.assign(36u, 1.0);
			in.cellStepScale[7] = std::numeric_limits<double>::quiet_NaN();
			in.cellStepScale[8] = 0.0;
			in.cellStepScale[14] = -1.0;
			in.cellStepScale[27] = std::numeric_limits<double>::infinity();
			// Valid small AQ scales: A2 c and the own-error bound shrink by 1/64 on the GPU Branch A.
			in.cellStepScale[15] = 0.125;
			in.cellStepScale[20] = 0.125;

			TdV2ChromaEngine cpuEng(cfg);
			ChromaGpuGuard gpuGuard(ctx.gpu, cfg);
			StandInRegistry siCpu, siGpu;
			const ChromaProcessResult cpuRes = cpuEng.ProcessFrame(in, &siCpu);
			const ChromaGpuProcessResult gpuRes = gpuGuard.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, &siGpu);

			Assert::IsTrue(gpuRes.succeeded, Msg("GPU Branch A run failed: %s", gpuRes.lastError.c_str()).c_str());
			Assert::IsTrue(cpuRes.coarseBandOnly && gpuRes.coarseBandOnly, L"Both engines must run coarse band only");

			const ActiveRect full = ActiveRect::Full(s.lumaW, s.lumaH);
			const double dCb = MaxAbsDiffRect(cpuRes.deliveredDeltaCb, gpuRes.deliveredDeltaCb, full);
			const double dCr = MaxAbsDiffRect(cpuRes.deliveredDeltaCr, gpuRes.deliveredDeltaCr, full);
			double dSmall = 0.0;
			const int smallCells[2] = { 15, 20 };
			for (int i = 0; i < 2; ++i)
			{
				const ActiveRect r = ChromaCellRect(smallCells[i] % 6, smallCells[i] / 6, 1, 1);
				dSmall = (std::max)(dSmall, (std::max)(MaxAbsDiffRect(cpuRes.deliveredDeltaCb, gpuRes.deliveredDeltaCb, r),
				                                         MaxAbsDiffRect(cpuRes.deliveredDeltaCr, gpuRes.deliveredDeltaCr, r)));
			}
			const double gpuMax = (std::max)(MaxAbsRect(gpuRes.deliveredDeltaCb, full), MaxAbsRect(gpuRes.deliveredDeltaCr, full));

			// Non-vacuity: the GPU really repairs the coarse band of this scene.
			Assert::IsTrue(gpuMax > 0.5, Msg("GPU Branch A must repair the coarse band (max|delta|=%.4f)", gpuMax).c_str());
			Assert::IsTrue(gpuRes.nonFiniteCells == 4u, Msg("GPU must close the 4 bad step-scale cells (nonFiniteCells=%zu)", gpuRes.nonFiniteCells).c_str());
			Assert::IsTrue(cpuRes.nonFiniteCells == gpuRes.nonFiniteCells && dCb < kChromaParityTol && dCr < kChromaParityTol,
				Msg("Branch A step-scale CPU/GPU parity: nonFiniteCells CPU=%zu GPU=%zu, max|dCb|=%.6f max|dCr|=%.6f "
				    "(small-scale cells %.6f), tol=%.3f",
				    cpuRes.nonFiniteCells, gpuRes.nonFiniteCells, dCb, dCr, dSmall, kChromaParityTol).c_str());
		}

		// =====================================================================================
		// HIGH-2 (GPU): TD_CELL_PX = 32 + deferred smooth Layer-4 guard keeps the Lever-3 projection
		// =====================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Pass5High2LumaGpuCellPx32SmoothGuardKeepsLever3Projection)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Pass5High2LumaGpuCellPx32SmoothGuardKeepsLever3Projection)
		{
			WarpCtx ctx;
			const int cellPx = 32;
			LumaScene s;
			BuildLumaScene(s, 96, 96, ActiveRect::Full(96, 96), cellPx, /*coherentOwnGrain=*/true, 0u);
			const FrameProcessInput in = MakeLumaInput(s, 8001);
			const TdV2Plane og = EngineOwnGrain(in);

			const Config cfgOn = LumaConfig(cellPx);
			Assert::IsTrue(cfgOn.enableSmoothLayer4Guard, L"Default config must defer the Layer-4 guard to Pass 4B");
			Config cfgOff = cfgOn;
			cfgOff.enableSmoothLayer4Guard = false;

			TdV2ReferenceEngine cpuEng(cfgOn);
			StandInRegistry siCpu;
			const FrameProcessResult cpu = cpuEng.ProcessFrame(in, &siCpu);
			LumaGpuGuard gOn(ctx.gpu, cfgOn);
			LumaGpuGuard gOff(ctx.gpu, cfgOff);
			const GpuProcessResult gpuOn = gOn.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
			const GpuProcessResult gpuOff = gOff.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
			Assert::IsTrue(gpuOn.succeeded && gpuOff.succeeded,
				Msg("GPU cellPx=32 runs failed: on='%s' off='%s'", gpuOn.lastError.c_str(), gpuOff.lastError.c_str()).c_str());

			// Scenario sanity on the CPU oracle: no Layer-4 add-back, and Lever 3 removes the doubled detail
			// (outputY departs from outputClean + ownGrain by the projection).
			const ActiveRect full = ActiveRect::Full(s.w, s.h);
			const int cellsW = (s.w + cellPx - 1) / cellPx;
			auto all = [](int, int) { return true; };
			const double cpuProj = MaxOwnGrainDeviation(cpu.outputY, cpu.outputClean, og, full, cellPx, cellsW, all);
			Assert::IsTrue(cpu.guardViolationCells == 0u && cpuProj > 0.5,
				Msg("Scenario must exercise Lever 3 without Layer-4 add-back: guardViolationCells=%zu projection=%.4f",
				    cpu.guardViolationCells, cpuProj).c_str());

			const double dOnOff = MaxAbsDiffRect(gpuOn.outputY, gpuOff.outputY, full);
			const double dOnCpu = MaxAbsDiffRect(gpuOn.outputY, cpu.outputY, full);
			const double dOffCpu = MaxAbsDiffRect(gpuOff.outputY, cpu.outputY, full);
			const double dClean = MaxAbsDiffRect(gpuOn.outputClean, cpu.outputClean, full);
			Assert::IsTrue(dOnOff <= kLumaParityTol && dOnCpu <= kLumaParityTol && dOffCpu <= kLumaParityTol && dClean <= kLumaParityTol,
				Msg("cellPx=32 Lever-3 projection: |GPU(smooth on)-GPU(smooth off)|=%.6f |GPU(on)-CPU|=%.6f |GPU(off)-CPU|=%.6f "
				    "|clean GPU-CPU|=%.6f, tol=%.4f",
				    dOnOff, dOnCpu, dOffCpu, dClean, kLumaParityTol).c_str());
		}

		// =====================================================================================
		// HIGH-3 (GPU): unidentified grid keeps the classical CPU Branch-A c under anti-correlated references
		// =====================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Pass5High3ChromaGpuCoarseOnlyAntiCorrelatedRefsMatchCpuBranchA)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Pass5High3ChromaGpuCoarseOnlyAntiCorrelatedRefsMatchCpuBranchA)
		{
			WarpCtx ctx;
			const Config cfg = MakePreset(Preset::Reference, Mode::On);

			// Scenario 0 (control): consistent references -> both engines repair the coarse band, in parity.
			// Scenario 1: opposite reference offsets (Cb +9/-9, Cr -7/+7) -> E[e_p e_n] < 0 in every cell, the bi-prediction
			//   indicator's signature; the unidentified grid has no M band to prove alignment, so CPU Branch A keeps the
			//   classical A3 c (= 0 here, no blend) and the GPU must do the same.
			for (int sc = 0; sc < 2; ++sc)
			{
				CoarseChromaScene s;
				if (sc == 0)
					BuildCoarseScene(s, 0.0, 0.0, 0.0, 0.0, 9701u);
				else
					BuildCoarseScene(s, 9.0, -9.0, -7.0, 7.0, 9711u);
				const ChromaProcessInput in = MakeCoarseInput(s, static_cast<uint64_t>(7201 + sc));

				TdV2ChromaEngine cpuEng(cfg);
				ChromaGpuGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry siCpu, siGpu;
				const ChromaProcessResult cpuRes = cpuEng.ProcessFrame(in, &siCpu);
				const ChromaGpuProcessResult gpuRes = gpuGuard.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, &siGpu);

				Assert::IsTrue(gpuRes.succeeded, Msg("scenario %d GPU run failed: %s", sc, gpuRes.lastError.c_str()).c_str());
				Assert::IsTrue(cpuRes.coarseBandOnly && gpuRes.coarseBandOnly, L"Both engines must run coarse band only");

				const ActiveRect full = ActiveRect::Full(s.lumaW, s.lumaH);
				const double cpuMax = (std::max)(MaxAbsRect(cpuRes.deliveredDeltaCb, full), MaxAbsRect(cpuRes.deliveredDeltaCr, full));
				const double gpuMax = (std::max)(MaxAbsRect(gpuRes.deliveredDeltaCb, full), MaxAbsRect(gpuRes.deliveredDeltaCr, full));
				const double dCb = MaxAbsDiffRect(cpuRes.deliveredDeltaCb, gpuRes.deliveredDeltaCb, full);
				const double dCr = MaxAbsDiffRect(cpuRes.deliveredDeltaCr, gpuRes.deliveredDeltaCr, full);

				if (sc == 0)
				{
					Assert::IsTrue(cpuMax > 0.5 && gpuMax > 0.5,
						Msg("Control must repair the coarse band on both engines (CPU max=%.4f GPU max=%.4f)", cpuMax, gpuMax).c_str());
				}
				else
				{
					// Scenario sanity on the CPU oracle: classical A1 = max(0, E[e_p e_n]) = 0 -> zero weights everywhere.
					Assert::IsTrue(cpuMax <= kCpuOwnGrainTol,
						Msg("Anti-correlated references must give the classical CPU Branch A no blend (CPU max|delta|=%.6f)", cpuMax).c_str());
				}
				Assert::IsTrue(dCb < kChromaParityTol && dCr < kChromaParityTol,
					Msg("scenario %d coarse-only CPU/GPU parity: max|dCb|=%.6f max|dCr|=%.6f (CPU max=%.4f GPU max=%.4f), tol=%.3f",
					    sc, dCb, dCr, cpuMax, gpuMax, kChromaParityTol).c_str());
			}
		}

		// =====================================================================================
		// HIGH-4 (CPU): Lever 3 abstains on partial cells too small for its 3-sigma..6-sigma test
		// =====================================================================================
		TEST_METHOD(Pass5High4Lever3AbstainsOnCellsTooSmallForThreeSigmaTest)
		{
			const int cellPx = kCanonicalBlockPx;
			const Config cfg = LumaConfig(cellPx);
			// Active rect 49x49 on 64x64: cells in column 3 / row 3 keep one active column / row (16 px, N_eff,H ~ 10.2),
			// corner cell (3, 3) keeps a single pixel (N_eff,H = 1). A 3-sigma..6-sigma ramp needs N_eff,H > 4 * 9 = 36.
			const ActiveRect act{ 0, 0, 49, 49 };
			const int cellsW = 4;
			auto partial = [](int cx, int cy) { return cx == 3 || cy == 3; };
			auto fullCell = [](int cx, int cy) { return cx < 3 && cy < 3; };

			// (A) Coherent ownGrain (Lever 3's premise): full cells project, partial cells must abstain.
			{
				LumaScene s;
				BuildLumaScene(s, 64, 64, act, cellPx, /*coherentOwnGrain=*/true, 0u);
				const FrameProcessInput in = MakeLumaInput(s, 8101);
				const TdV2Plane og = EngineOwnGrain(in);
				TdV2ReferenceEngine eng(cfg);
				const FrameProcessResult r = eng.ProcessFrame(in, nullptr);

				const double fullProj = MaxOwnGrainDeviation(r.outputY, r.outputClean, og, act, cellPx, cellsW, fullCell);
				const double partialDelta = MaxDeltaInCells(r.outputClean, s.clean, act, cellPx, cellsW, partial);
				const double partialDev = MaxOwnGrainDeviation(r.outputY, r.outputClean, og, act, cellPx, cellsW, partial);
				Assert::IsTrue(r.guardViolationCells == 0u && fullProj > 0.5 && partialDelta > 0.5,
					Msg("Scenario must exercise Lever 3 on full cells and modify partial cells without Layer-4 add-back: "
					    "guardViolationCells=%zu fullProjection=%.4f partialMax|delta|=%.4f",
					    r.guardViolationCells, fullProj, partialDelta).c_str());
				Assert::IsTrue(partialDev <= kCpuOwnGrainTol,
					Msg("Coherent case: Lever 3 must abstain on cells too small for its test (own grain bit-exact): "
					    "max|outY-(clean+ownGrain)| on partial cells=%.6f", partialDev).c_str());
			}

			// (B) Pure random film grain (12 independent realisations): never stripped on cells too small for the test.
			//     A frame where the Layer-4 guard engages is not scored (its add-back is a separate, intended edit of outputY);
			//     at least 8 of the 12 frames must be scored.
			double worst = 0.0;
			int worstSeed = -1;
			int scored = 0;
			for (uint32_t seed = 0u; seed < 12u; ++seed)
			{
				LumaScene s;
				BuildLumaScene(s, 64, 64, act, cellPx, /*coherentOwnGrain=*/false, seed);
				const FrameProcessInput in = MakeLumaInput(s, 8110 + seed);
				const TdV2Plane og = EngineOwnGrain(in);
				TdV2ReferenceEngine eng(cfg);
				const FrameProcessResult r = eng.ProcessFrame(in, nullptr);
				if (r.guardViolationCells != 0u)
					continue;
				++scored;
				const double dev = MaxOwnGrainDeviation(r.outputY, r.outputClean, og, act, cellPx, cellsW, partial);
				if (dev > worst)
				{
					worst = dev;
					worstSeed = static_cast<int>(seed);
				}
			}
			Assert::IsTrue(scored >= 8, Msg("Random grain: only %d of 12 frames free of Layer-4 add-back (need 8)", scored).c_str());
			Assert::IsTrue(worst <= kCpuOwnGrainTol,
				Msg("Random grain: own grain stripped on a partial cell (worst seed %d, max|outY-(clean+ownGrain)|=%.6f, %d frames scored)",
				    worstSeed, worst, scored).c_str());
		}

		// =====================================================================================
		// HIGH-4 (GPU parity): the GPU Lever 3 abstains on the same partial cells
		// =====================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Pass5High4GpuLever3PartialCellsAbstainLikeCpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Pass5High4GpuLever3PartialCellsAbstainLikeCpu)
		{
			WarpCtx ctx;
			const int cellPx = kCanonicalBlockPx;
			const Config cfg = LumaConfig(cellPx);
			const ActiveRect act{ 0, 0, 49, 49 };
			const int cellsW = 4;
			auto partial = [](int cx, int cy) { return cx == 3 || cy == 3; };

			LumaScene s;
			BuildLumaScene(s, 64, 64, act, cellPx, /*coherentOwnGrain=*/true, 0u);
			const FrameProcessInput in = MakeLumaInput(s, 8201);
			const TdV2Plane og = EngineOwnGrain(in);

			TdV2ReferenceEngine cpuEng(cfg);
			const FrameProcessResult cpu = cpuEng.ProcessFrame(in, nullptr);
			LumaGpuGuard gpuGuard(ctx.gpu, cfg);
			const GpuProcessResult gpu = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
			Assert::IsTrue(gpu.succeeded, Msg("GPU run failed: %s", gpu.lastError.c_str()).c_str());

			const ActiveRect full = ActiveRect::Full(s.w, s.h);
			const double dY = MaxAbsDiffRect(gpu.outputY, cpu.outputY, full);
			const double gpuPartialDev = MaxOwnGrainDeviation(gpu.outputY, gpu.outputClean, og, act, cellPx, cellsW, partial);
			const double gpuPartialDelta = MaxDeltaInCells(gpu.outputClean, s.clean, act, cellPx, cellsW, partial);
			Assert::IsTrue(gpuPartialDelta > 0.5,
				Msg("GPU must modify the partial cells (max|delta|=%.4f)", gpuPartialDelta).c_str());
			Assert::IsTrue(gpuPartialDev <= kLumaParityTol && dY <= kLumaParityTol,
				Msg("GPU Lever 3 on partial cells: max|outY-(clean+ownGrain)|=%.6f, |GPU-CPU outputY|=%.6f, tol=%.4f",
				    gpuPartialDev, dY, kLumaParityTol).c_str());
		}
	};
}
}
