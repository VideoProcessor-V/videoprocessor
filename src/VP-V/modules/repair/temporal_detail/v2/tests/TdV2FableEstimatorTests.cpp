// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-OPT-1: Fable 5.2 own-cell band-energy estimator switch (owner rulings 2026-11-28 s5; optimisation-track brief
// C:\dev\gemini-handoff\reviews\2026-11-28_td-opt-track-brief.md item 1). Synthetic unit tests only; the TD lead measures
// real footage on the Step-0 harness.
//
// The estimator per cell, band b and active reference k (own-cell 1x1 pixels of ownCkk; cell-centred on L):
//   Antisymmetric c = (E_y - g) - (E_x - g), Full c = (E_y - g) - M, MinGuarded c = (E_y - g) - max(E_x - g, M),
//   c = max(0, c - z se), se = sqrt(2 (E_x^2 + E_y^2 - 2 M^2) / N_eff), z = kMinLockSeparationZ = 2, then 0 <= c <= C_kk,
//   and the convex solver w = C^-1 c with its 1% trace regulariser.
// Scenes are built so the expected weights follow in closed form from that definition:
//   - extra detail on a flat current (E_x = M = 0): w = (1 - z sqrt(2 / N_eff)) / 1.01 on M and H, for every form;
//   - mirror equal-quality frames (y = 2 base - x, so E_y = E_x and M = -E_x, se = 0): Antisymmetric / MinGuarded c = 0,
//     Full c = 2 E_x of C_kk = 4 E_x, w = 0.5 / 1.01;
//   - blurrier reference (periodic texture, interior cells): c < 0 for every form, w = 0.
// GPU tests run on D3D11 WARP (software adapter) as the other TD v2 GPU suites.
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
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Metrics.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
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
namespace TdV2FableEstimatorNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	// Parity contracts already used by the TD v2 suites: luma 1e-3 code (TdV2GpuWarpTests), chroma 1e-2 code (Sota3).
	constexpr double kLumaParityTol = 1e-3;
	constexpr double kChromaParityTol = 1e-2;
	// FP64 closed-form weight tolerance (the CPU engine accumulates the own-cell sums in double).
	constexpr double kClosedFormTol = 1e-6;
	// Numerically zero weight: the mirror scene cancels E_y - E_x exactly in theory; FP64 rounding of the band filters
	// leaves a residue many orders below this (a weight of 1e-9 moves a pixel by far less than 1e-6 code).
	constexpr double kNumericalZeroW = 1e-9;
	static const FableForm kAllForms[3] = { FableForm::Antisymmetric, FableForm::Full, FableForm::MinGuarded };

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
		char buf[1024];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static const char* FormName(FableForm f) { return FableFormToken(f); }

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

	static bool BitIdentical(const TdV2Plane& a, const TdV2Plane& b)
	{
		return a.w == b.w && a.h == b.h && a.v == b.v;
	}

	// Reference preset, Mode::On, FableEnergy estimator with `form` at `cellPx` (long anchor off as the TD v2 fixtures).
	static Config FableConfig(FableForm form, int cellPx)
	{
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.cellPx = cellPx;
		cfg.grainCellPx = cellPx;
		cfg.enableLongAnchor = false;
		cfg.blindEstimatorMode = BlindEstimatorMode::FableEnergy;
		cfg.fableForm = form;
		return cfg;
	}

	static Config CurrentConfig(int cellPx)
	{
		Config cfg = FableConfig(FableForm::Antisymmetric, cellPx);
		cfg.blindEstimatorMode = BlindEstimatorMode::Current;
		return cfg;
	}

	// One grain-free frame pair: received == clean (no own grain), one previous peak along still motion.
	static FrameProcessInput OneRefInput(const TdV2Plane& cur, const TdV2Plane& ref, const CellMotionField& still, uint64_t seq)
	{
		FrameProcessInput in;
		in.seq = seq;
		in.receivedY = cur;
		in.hasCleanSplit = true;
		in.cleanY = cur;
		in.prevPeak.cleanPlane = &ref;
		in.prevPeak.motion = &still;
		return in;
	}

	// Closed-form weight on a flat current with orthogonal extra detail in the reference (E_x = M = 0 on M and H):
	// c = E_y (1 - z sqrt(2 / N_eff)), C_kk = E_y, w = c / (C_kk (1 + trace regulariser)).
	static double ExtraDetailWeight(int band, int cellPx)
	{
		const double nEff = EffectiveSamplesForBand(band, static_cast<double>(cellPx) * static_cast<double>(cellPx));
		const double keep = 1.0 - ForensicGopCadenceLock::kMinLockSeparationZ * std::sqrt(2.0 / nEff);
		return keep > 0.0 ? keep / (1.0 + kDefaultTraceRegScale) : 0.0;
	}

	// Mid + fine detail pattern (sinusoids and a checkerboard), zero mean.
	static double DetailPattern(int x, int y)
	{
		const double fx = static_cast<double>(x);
		const double fy = static_cast<double>(y);
		const double checker = (((x + y) & 1) != 0) ? -5.0 : 5.0;
		return 12.0 * std::sin(2.0 * kPi * fx / 6.0) * std::sin(2.0 * kPi * fy / 7.0) + checker;
	}

	// Periodic texture whose periods (16, 8, 2) divide the 16-px cell, so interior cell windows see exact spectral moments.
	static double PeriodicTexture(int x, int y)
	{
		const double fx = static_cast<double>(x);
		const double fy = static_cast<double>(y);
		const double checker = (((x + y) & 1) != 0) ? -6.0 : 6.0;
		return 20.0 * std::sin(2.0 * kPi * fx / 8.0) + 20.0 * std::sin(2.0 * kPi * fy / 8.0) +
		       10.0 * std::sin(2.0 * kPi * (fx + fy) / 16.0) + checker;
	}

	// Separable Gaussian blur (clamp-to-edge) used only to build a blurrier reference.
	static TdV2Plane BlurPlane(const TdV2Plane& src, double sigma)
	{
		const int r = static_cast<int>(std::ceil(3.0 * sigma));
		std::vector<double> taps(static_cast<size_t>(2 * r + 1));
		double sum = 0.0;
		for (int i = -r; i <= r; ++i)
		{
			taps[static_cast<size_t>(i + r)] = std::exp(-0.5 * (static_cast<double>(i) * i) / (sigma * sigma));
			sum += taps[static_cast<size_t>(i + r)];
		}
		for (double& t : taps)
			t /= sum;
		TdV2Plane tmp(src.w, src.h, 0.0), out(src.w, src.h, 0.0);
		for (int y = 0; y < src.h; ++y)
			for (int x = 0; x < src.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i)
					acc += taps[static_cast<size_t>(i + r)] * src.at((std::max)(0, (std::min)(src.w - 1, x + i)), y);
				tmp.at(x, y) = acc;
			}
		for (int y = 0; y < src.h; ++y)
			for (int x = 0; x < src.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i)
					acc += taps[static_cast<size_t>(i + r)] * tmp.at(x, (std::max)(0, (std::min)(src.h - 1, y + i)));
				out.at(x, y) = acc;
			}
		return out;
	}

	// Two-reference deficit scene for the bypass and parity tests: master texture, current = coarse + 40% / 20% of the
	// master detail bands (the coding loss), both peaks = master + independent sigma-0.6 coding noise.
	struct DeficitScene
	{
		int w = 0, h = 0;
		TdV2Plane master, cur, prev, next;
		CellMotionField still;
	};

	static void BuildDeficitScene(DeficitScene& s, int w, int h, int cellPx, uint32_t seed)
	{
		s.w = w;
		s.h = h;
		s.master = TdV2Plane(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				s.master.at(x, y) = 480.0 + PeriodicTexture(x, y) + 0.5 * DetailPattern(x, y);
		const ThreeBandPlanes mb = DecomposeActiveBands(s.master, ActiveRect::Full(w, h));
		s.cur = TdV2Plane(w, h, 0.0);
		for (size_t i = 0; i < s.cur.v.size(); ++i)
			s.cur.v[i] = mb.L.v[i] + 0.4 * mb.M.v[i] + 0.2 * mb.H.v[i];
		std::mt19937 rP(seed), rN(seed + 7u);
		std::normal_distribution<double> nd(0.0, 0.6);
		s.prev = s.master;
		s.next = s.master;
		for (size_t i = 0; i < s.prev.v.size(); ++i)
		{
			s.prev.v[i] += nd(rP);
			s.next.v[i] += nd(rN);
		}
		s.still = CellMotionField::Uniform(w / cellPx, h / cellPx, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	}

	static FrameProcessInput TwoRefInput(const DeficitScene& s, uint64_t seq)
	{
		FrameProcessInput in;
		in.seq = seq;
		in.receivedY = s.cur;
		in.hasCleanSplit = true;
		in.cleanY = s.cur;
		in.prevPeak.cleanPlane = &s.prev;
		in.prevPeak.motion = &s.still;
		in.nextPeak.cleanPlane = &s.next;
		in.nextPeak.motion = &s.still;
		return in;
	}

	// ---- Chroma helpers (identified native 4:2:0 and unidentified 4:4:4 scenes) ----
	struct ChromaScene
	{
		int lumaW = 64, lumaH = 64;
		TdV2Plane curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		CellMotionField still;
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> lumaW3;
		RefRole lumaRoles[kMaxBlendRefs] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::PrevPeak, RefRole::PrevPeak };
	};

	static void BuildChromaScene(ChromaScene& s, int subX, int subY, uint32_t seed)
	{
		const int cW = s.lumaW / subX;
		const int cH = s.lumaH / subY;
		s.curCb = TdV2Plane(cW, cH, 512.0);
		s.curCr = TdV2Plane(cW, cH, 512.0);
		s.prevCb = s.curCb; s.prevCr = s.curCr; s.nextCb = s.curCb; s.nextCr = s.curCr;
		std::mt19937 rP(seed), rN(seed + 1u);
		std::normal_distribution<double> nd(0.0, 0.35);
		for (int y = 0; y < cH; ++y)
			for (int x = 0; x < cW; ++x)
			{
				const double sv = 20.0 * std::sin(2.0 * kPi * (static_cast<double>(x) / 5.0 + static_cast<double>(y) / 6.0) + 0.4);
				const double ramp = 0.35 * static_cast<double>(x) - 0.25 * static_cast<double>(y);
				s.curCb.at(x, y) = 512.0 + ramp + 0.25 * sv;
				s.curCr.at(x, y) = 512.0 - ramp - 0.25 * sv;
				s.prevCb.at(x, y) = 512.0 + ramp + sv + nd(rP);
				s.prevCr.at(x, y) = 512.0 - ramp - sv + nd(rP);
				s.nextCb.at(x, y) = 512.0 + ramp + sv + nd(rN);
				s.nextCr.at(x, y) = 512.0 - ramp - sv + nd(rN);
			}
		const int cw = s.lumaW / kCanonicalBlockPx;
		const int ch = s.lumaH / kCanonicalBlockPx;
		s.still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		for (int b = 0; b < 3; ++b)
			for (int k = 0; k < kMaxBlendRefs; ++k)
				s.lumaW3[b][k].assign(nCells, k == 0 ? 0.4 : (k == 1 ? 0.3 : 0.0));
	}

	static ChromaProcessInput MakeChromaInput(const ChromaScene& s, bool identified, bool withLumaWeights, uint64_t seq)
	{
		ChromaProcessInput in;
		in.seq = seq;
		in.lumaW = s.lumaW;
		in.lumaH = s.lumaH;
		in.deliveredFormat = identified ? DeliveredChromaFormat::Yuv420 : DeliveredChromaFormat::Yuv444;
		in.codedSubsampling = ChromaSubsampling::Yuv420;
		in.gridStatus = identified ? ChromaGridStatus::Identified : ChromaGridStatus::Unidentified;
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
		if (withLumaWeights)
		{
			in.lumaCellWeights = &s.lumaW3;
			in.lumaRefRoles = s.lumaRoles;
			in.lumaActiveRefCount = 2;
		}
		return in;
	}

	TEST_CLASS(TdV2FableEstimatorTests)
	{
	public:
		// =====================================================================================
		// 1. Reference = current + orthogonal extra detail: every form imports the derived-margin weight; w ~ 1 once the
		//    cell carries enough independent samples (64-px cells). Current estimator is the negative control.
		// =====================================================================================
		TEST_METHOD(FableExtraDetailImportsTheDerivedMarginWeight)
		{
			const int w = 128, h = 128;
			TdV2Plane cur(w, h, 512.0), ref(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					ref.at(x, y) = 512.0 + DetailPattern(x, y);

			for (int cellPx : { 16, 64 })
			{
				const int cw = w / cellPx, ch = h / cellPx;
				const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				const double expM = ExtraDetailWeight(1, cellPx);
				const double expH = ExtraDetailWeight(2, cellPx);
				const double capL = ExtraDetailWeight(0, cellPx);
				for (FableForm form : kAllForms)
				{
					TdV2ReferenceEngine eng(FableConfig(form, cellPx));
					StandInRegistry si;
					const FrameProcessResult r = eng.ProcessFrame(OneRefInput(cur, ref, still, 11), &si);
					Assert::IsTrue(r.fableEnergyEstimatorActive && si.IsActive(StandInKind::FableEnergyEstimatorActive) &&
					               si.Detail(StandInKind::FableEnergyEstimatorActive) == FormName(form),
						Msg("cell %d %s: the Fable estimator must be active and named on the status line", cellPx, FormName(form)).c_str());
					Assert::IsTrue(r.lumaActiveRefCount == 1, L"one reference expected");
					for (size_t ci = 0; ci < static_cast<size_t>(cw * ch); ++ci)
					{
						const double wL = r.lumaCellWeights[0][0][ci];
						const double wM = r.lumaCellWeights[1][0][ci];
						const double wH = r.lumaCellWeights[2][0][ci];
						Assert::IsTrue(std::fabs(wM - expM) <= kClosedFormTol && std::fabs(wH - expH) <= kClosedFormTol,
							Msg("cell %d %s cell %zu: wM=%.7f (want %.7f) wH=%.7f (want %.7f)", cellPx, FormName(form), ci, wM, expM, wH, expH).c_str());
						Assert::IsTrue(wL >= 0.0 && wL <= capL + kClosedFormTol,
							Msg("cell %d %s cell %zu: wL=%.7f must stay in [0, %.7f] (centred L, raw C_kk)", cellPx, FormName(form), ci, wL, capL).c_str());
						if (capL <= 0.0)
							Assert::IsTrue(wL == 0.0, Msg("cell %d: the 2-sigma margin must close L at N_eff < 8 (wL=%.7f)", cellPx, wL).c_str());
					}
					if (cellPx == 64)
						Assert::IsTrue(expM >= 0.85 && expH >= 0.90,
							Msg("64-px cells: extra detail must import w ~ 1 (M %.4f, H %.4f)", expM, expH).c_str());
				}
				// Negative control: the Current estimator does not produce the Fable weights on the same input.
				TdV2ReferenceEngine engCur(CurrentConfig(cellPx));
				const FrameProcessResult rc = engCur.ProcessFrame(OneRefInput(cur, ref, still, 11), nullptr);
				Assert::IsFalse(rc.fableEnergyEstimatorActive, L"Current mode must not report the Fable estimator");
				Assert::IsTrue(std::fabs(rc.lumaCellWeights[1][0][0] - expM) > 1e-3,
					Msg("cell %d control: Current estimator M weight %.6f must differ from the Fable value %.6f", cellPx,
					    rc.lumaCellWeights[1][0][0], expM).c_str());
			}
		}

		// =====================================================================================
		// 2. Two equal-quality frames, deterministic mirror (y = 2 base - x): Antisymmetric / MinGuarded never average
		//    equals (w = 0 on every band); Full returns the least-squares mix w = 0.5 / 1.01 on M and H.
		// =====================================================================================
		TEST_METHOD(FableMirrorEqualFramesAntiAndMinRefuseFullAverages)
		{
			const int w = 128, h = 128, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx;
			std::mt19937 rng(4401u);
			std::normal_distribution<double> nd(0.0, 8.0);
			TdV2Plane cur(w, h, 0.0), ref(w, h, 0.0);
			for (size_t i = 0; i < cur.v.size(); ++i)
			{
				const double e = nd(rng);
				cur.v[i] = 512.0 + e;
				ref.v[i] = 512.0 - e;
			}
			const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			const double fullW = 0.5 / (1.0 + kDefaultTraceRegScale);
			for (FableForm form : kAllForms)
			{
				TdV2ReferenceEngine eng(FableConfig(form, cellPx));
				const FrameProcessResult r = eng.ProcessFrame(OneRefInput(cur, ref, still, 21), nullptr);
				Assert::IsTrue(r.fableEnergyEstimatorActive, Msg("%s: Fable estimator must be active", FormName(form)).c_str());
				double maxW = 0.0, minFullMH = 1.0, maxFullMH = 0.0, maxFullL = 0.0;
				for (size_t ci = 0; ci < static_cast<size_t>(cw * ch); ++ci)
				{
					for (int b = 0; b < 3; ++b)
						maxW = (std::max)(maxW, r.lumaCellWeights[b][0][ci]);
					for (int b = 1; b < 3; ++b)
					{
						minFullMH = (std::min)(minFullMH, r.lumaCellWeights[b][0][ci]);
						maxFullMH = (std::max)(maxFullMH, r.lumaCellWeights[b][0][ci]);
					}
					maxFullL = (std::max)(maxFullL, r.lumaCellWeights[0][0][ci]);
				}
				if (form == FableForm::Full)
					Assert::IsTrue(std::fabs(minFullMH - fullW) <= kClosedFormTol && std::fabs(maxFullMH - fullW) <= kClosedFormTol &&
					               maxFullL <= fullW + kClosedFormTol,
						Msg("Full: M/H weights in [%.7f, %.7f] must equal %.7f; L max %.7f <= %.7f",
						    minFullMH, maxFullMH, fullW, maxFullL, fullW).c_str());
				else
					Assert::IsTrue(maxW <= kNumericalZeroW,
						Msg("%s: mirror equal frames must never be averaged (max w = %.3e, numerical zero %.0e)", FormName(form), maxW, kNumericalZeroW).c_str());
			}
		}

		// =====================================================================================
		// 3. Two equal-quality frames with INDEPENDENT errors: Antisymmetric / MinGuarded abstain (the 2-sigma margin rejects
		//    the equal-energy null), Full mixes (positive weights).
		// =====================================================================================
		TEST_METHOD(FableIndependentEqualFramesAntiAndMinAbstainFullMixes)
		{
			const int w = 128, h = 128, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx;
			const size_t nCells = static_cast<size_t>(cw * ch);
			std::mt19937 rng0(5501u), rng1(5502u);
			std::normal_distribution<double> nd(0.0, 6.0);
			TdV2Plane cur(w, h, 0.0), ref(w, h, 0.0);
			for (size_t i = 0; i < cur.v.size(); ++i)
			{
				cur.v[i] = 512.0 + nd(rng0);
				ref.v[i] = 512.0 + nd(rng1);
			}
			const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			double meanW[3][3] = {};
			int nonZero[3][3] = {};
			for (int fi = 0; fi < 3; ++fi)
			{
				TdV2ReferenceEngine eng(FableConfig(kAllForms[fi], cellPx));
				const FrameProcessResult r = eng.ProcessFrame(OneRefInput(cur, ref, still, 31), nullptr);
				Assert::IsTrue(r.fableEnergyEstimatorActive, L"Fable estimator must be active");
				for (int b = 0; b < 3; ++b)
				{
					for (size_t ci = 0; ci < nCells; ++ci)
					{
						const double wv = r.lumaCellWeights[b][0][ci];
						meanW[fi][b] += wv / static_cast<double>(nCells);
						if (wv > 0.0)
							++nonZero[fi][b];
					}
				}
			}
			for (int fi : { 0, 2 })
				for (int b = 1; b < 3; ++b)
					Assert::IsTrue(meanW[fi][b] <= 0.02 && nonZero[fi][b] <= 6,
						Msg("%s band %d: equal independent frames must be left alone (mean w %.4f, %d of %zu cells > 0)",
						    FormName(kAllForms[fi]), b, meanW[fi][b], nonZero[fi][b], nCells).c_str());
			Assert::IsTrue(meanW[1][1] >= 0.08 && meanW[1][2] >= 0.20 &&
			               meanW[1][1] > 4.0 * meanW[0][1] && meanW[1][2] > 4.0 * meanW[0][2],
				Msg("Full must mix equal independent frames: mean w M %.4f H %.4f (Antisymmetric %.4f / %.4f)",
				    meanW[1][1], meanW[1][2], meanW[0][1], meanW[0][2]).c_str());
		}

		// =====================================================================================
		// 4. Blurrier reference: no form ever imports it (w = 0 on every band of every interior cell).
		// =====================================================================================
		TEST_METHOD(FableBlurrierReferenceNeverImports)
		{
			const int w = 128, h = 128, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx;
			TdV2Plane cur(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					cur.at(x, y) = 512.0 + PeriodicTexture(x, y);
			const TdV2Plane ref = BlurPlane(cur, 1.2);
			const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			for (FableForm form : kAllForms)
			{
				TdV2ReferenceEngine eng(FableConfig(form, cellPx));
				const FrameProcessResult r = eng.ProcessFrame(OneRefInput(cur, ref, still, 41), nullptr);
				Assert::IsTrue(r.fableEnergyEstimatorActive, Msg("%s: Fable estimator must be active", FormName(form)).c_str());
				double maxW = 0.0;
				for (int cy = 1; cy < ch - 1; ++cy)
					for (int cx = 1; cx < cw - 1; ++cx)
						for (int b = 0; b < 3; ++b)
							maxW = (std::max)(maxW, r.lumaCellWeights[b][0][static_cast<size_t>(cy * cw + cx)]);
				Assert::IsTrue(maxW == 0.0, Msg("%s: a blurrier reference must never be imported (max w = %.9f)", FormName(form), maxW).c_str());
			}
		}

		// =====================================================================================
		// 5. Grain: own grain bit-exact (betaOwn >= 0.98) and foreign grain <= 0.02 with 15% split leakage, every form, with
		//    a real (non-vacuous) clean-layer repair.
		// =====================================================================================
		TEST_METHOD(FableKeepsOwnGrainAndRejectsForeignGrain)
		{
			const int w = 96, h = 96, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx;
			const size_t n = static_cast<size_t>(w) * h;
			TdV2Plane master(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					master.at(x, y) = 500.0 + PeriodicTexture(x, y) + 0.5 * DetailPattern(x, y);
			const ThreeBandPlanes mb = DecomposeActiveBands(master, ActiveRect::Full(w, h));
			TdV2Plane valley(w, h, 0.0);
			for (size_t i = 0; i < n; ++i)
				valley.v[i] = mb.L.v[i] + 0.4 * mb.M.v[i] + 0.2 * mb.H.v[i];
			std::mt19937 rng(6601u);
			std::normal_distribution<double> code(0.0, 0.8), grain(0.0, 14.0);
			const double leak = 0.15;
			std::vector<double> og(n), fgP(n), fgN(n);
			TdV2Plane recv(w, h), cleanImp(w, h), prevImp(w, h), nextImp(w, h);
			for (size_t i = 0; i < n; ++i)
			{
				og[i] = grain(rng);
				fgP[i] = grain(rng);
				fgN[i] = grain(rng);
				recv.v[i] = valley.v[i] + og[i];
				cleanImp.v[i] = valley.v[i] + leak * og[i];
				prevImp.v[i] = master.v[i] + code(rng) + leak * fgP[i];
				nextImp.v[i] = master.v[i] + code(rng) + leak * fgN[i];
			}
			const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			FrameProcessInput in;
			in.seq = 51;
			in.receivedY = recv;
			in.hasCleanSplit = true;
			in.cleanY = cleanImp;
			in.retainedGrainVar.assign(static_cast<size_t>(cw * ch), (leak * 14.0) * (leak * 14.0));
			in.prevPeak.cleanPlane = &prevImp;
			in.prevPeak.motion = &still;
			in.nextPeak.cleanPlane = &nextImp;
			in.nextPeak.motion = &still;

			auto mse = [&](const TdV2Plane& a) { double s = 0.0; for (size_t i = 0; i < n; ++i) { const double d = a.v[i] - master.v[i]; s += d * d; } return s / static_cast<double>(n); };
			const double mseBase = mse(valley);
			for (FableForm form : kAllForms)
			{
				Config cfg = FableConfig(form, cellPx);
				cfg.pixelBoundKappa = 3.0;
				TdV2ReferenceEngine eng(cfg);
				const FrameProcessResult r = eng.ProcessFrame(in, nullptr);
				Assert::IsTrue(r.fableEnergyEstimatorActive, Msg("%s: Fable estimator must be active", FormName(form)).c_str());
				TdV2Plane repaired(w, h, 0.0);
				for (size_t i = 0; i < n; ++i)
					repaired.v[i] = valley.v[i] + (r.outputClean.v[i] - cleanImp.v[i]);
				const double mseOut = mse(repaired);
				const GrainTransferReport gp = EvaluateGrainTransfer(master.v.data(), og.data(), fgP.data(), r.outputY.v.data(), n);
				const GrainTransferReport gn = EvaluateGrainTransfer(master.v.data(), og.data(), fgN.data(), r.outputY.v.data(), n);
				Assert::IsTrue(mseOut < 0.8 * mseBase,
					Msg("%s: non-vacuity - the clean layer must move towards the master (MSE %.3f -> %.3f)", FormName(form), mseBase, mseOut).c_str());
				Assert::IsTrue(gp.valid && gn.valid && gp.betaOwn >= kGrainBarMinBetaOwn &&
				               std::fabs(gp.betaForeign) <= kGrainBarMaxBetaForeign && std::fabs(gn.betaForeign) <= kGrainBarMaxBetaForeign,
					Msg("%s: grain bar betaOwn %.4f (>= %.2f), betaForeign prev %.4f next %.4f (<= %.2f)", FormName(form),
					    gp.betaOwn, kGrainBarMinBetaOwn, gp.betaForeign, gn.betaForeign, kGrainBarMaxBetaForeign).c_str());
			}
		}

		// =====================================================================================
		// 6. Bypassed layers: no A2e prior, no single-ref A2 fallback, 1x1 on every band whatever the pooling switches,
		//    EB shrinkage and the 2-frame same-role pool inert. Current estimator is the negative control for pooling.
		// =====================================================================================
		TEST_METHOD(FableBypassesPriorsPoolingShrinkageAndTwoFramePool)
		{
			const int cellPx = 16;
			DeficitScene s;
			BuildDeficitScene(s, 96, 96, cellPx, 7701u);
			const FrameProcessInput in = TwoRefInput(s, 61);

			// (a) Two references: the A2e prior stays invalid and the estimator is named.
			{
				TdV2ReferenceEngine eng(FableConfig(FableForm::MinGuarded, cellPx));
				StandInRegistry si;
				const FrameProcessResult r = eng.ProcessFrame(in, &si);
				Assert::IsTrue(r.fableEnergyEstimatorActive && si.IsActive(StandInKind::FableEnergyEstimatorActive) &&
				               si.Detail(StandInKind::FableEnergyEstimatorActive) == "min-guarded",
					L"MinGuarded must be active and named");
				Assert::IsFalse(r.empiricalOwnError.valid, L"the A2e frame prior must be bypassed in Fable mode");
				double maxW = 0.0;
				for (int b = 0; b < 3; ++b)
					for (int k = 0; k < 2; ++k)
						for (double wv : r.lumaCellWeights[b][k])
							maxW = (std::max)(maxW, wv);
				Assert::IsTrue(maxW > 0.05, Msg("non-vacuity: the deficit scene must import (max w %.4f)", maxW).c_str());
			}
			// (b) One reference: no SingleRefA1ToA2Fallback (no A1 / A2 in this mode); the Current estimator engages it.
			{
				FrameProcessInput in1 = in;
				in1.nextPeak = ReferenceInput{};
				TdV2ReferenceEngine eng(FableConfig(FableForm::Antisymmetric, cellPx));
				StandInRegistry si;
				(void)eng.ProcessFrame(in1, &si);
				Assert::IsFalse(si.IsActive(StandInKind::SingleRefA1ToA2Fallback), L"Fable mode must not use the A1 -> A2 fallback");
				TdV2ReferenceEngine engCur(CurrentConfig(cellPx));
				StandInRegistry siCur;
				(void)engCur.ProcessFrame(in1, &siCur);
				Assert::IsTrue(siCur.IsActive(StandInKind::SingleRefA1ToA2Fallback), L"control: the Current estimator falls back to A2 on one ref");
			}
			// (c) Pooling switches and EB shrinkage cannot change a Fable frame (1x1 own-cell on every band).
			{
				Config cfgPool = FableConfig(FableForm::Antisymmetric, cellPx); // Reference: 3x3 H, 5x5 L, 3x3 M, EB on
				Config cfg1x1 = cfgPool;
				cfg1x1.enableBandDependentPool = false;
				cfg1x1.momentPoolRadiusCells = 0;
				cfg1x1.enableEmpiricalBayesShrinkage = false;
				TdV2ReferenceEngine ePool(cfgPool), e1x1(cfg1x1);
				const FrameProcessResult rPool = ePool.ProcessFrame(in, nullptr);
				const FrameProcessResult r1x1 = e1x1.ProcessFrame(in, nullptr);
				Assert::IsTrue(BitIdentical(rPool.outputY, r1x1.outputY),
					Msg("Fable output must not depend on the pooling / EB switches (max diff %.9f)", MaxAbsDiff(rPool.outputY, r1x1.outputY)).c_str());
				Config cCurPool = cfgPool, cCur1x1 = cfg1x1;
				cCurPool.blindEstimatorMode = BlindEstimatorMode::Current;
				cCur1x1.blindEstimatorMode = BlindEstimatorMode::Current;
				TdV2ReferenceEngine cPool(cCurPool), c1x1(cCur1x1);
				Assert::IsFalse(BitIdentical(cPool.ProcessFrame(in, nullptr).outputY, c1x1.ProcessFrame(in, nullptr).outputY),
					L"control: the Current estimator does depend on the pooling switches");
			}
			// (d) The 2-frame same-role statistics pool is inert under the Fable estimator over a two-frame sequence.
			{
				Config cfgOff = FableConfig(FableForm::Full, cellPx);
				Config cfgOn = cfgOff;
				cfgOn.enableTwoFrameSameRoleStatsPool = true;
				TdV2ReferenceEngine eOff(cfgOff), eOn(cfgOn);
				FrameProcessInput f1 = in, f2 = in;
				f1.frameRole = QualityPattern::FrameRole::NonReference;
				f2.frameRole = QualityPattern::FrameRole::NonReference;
				f2.seq = f1.seq + 1;
				(void)eOff.ProcessFrame(f1, nullptr);
				(void)eOn.ProcessFrame(f1, nullptr);
				const FrameProcessResult rOff = eOff.ProcessFrame(f2, nullptr);
				const FrameProcessResult rOn = eOn.ProcessFrame(f2, nullptr);
				Assert::IsTrue(BitIdentical(rOff.outputY, rOn.outputY),
					Msg("the 2-frame pool must be inert in Fable mode (max diff %.9f)", MaxAbsDiff(rOff.outputY, rOn.outputY)).c_str());
			}
		}

		// =====================================================================================
		// 7. VP-V key td_blind_estimator, BuildTdV2Config mapping, status line naming the active estimator.
		// =====================================================================================
		TEST_METHOD(FableSettingsKeyConfigAndStatusLine)
		{
			struct Case { const char* value; BlindEstimatorMode mode; FableForm form; const char* status; };
			const Case cases[] = {
				{ "current", BlindEstimatorMode::Current, FableForm::Antisymmetric, "estimator=current" },
				{ "fable_anti", BlindEstimatorMode::FableEnergy, FableForm::Antisymmetric, "estimator=fable band-energy (antisymmetric" },
				{ "Fable_Full", BlindEstimatorMode::FableEnergy, FableForm::Full, "estimator=fable band-energy (full" },
				{ " fable_min ", BlindEstimatorMode::FableEnergy, FableForm::MinGuarded, "estimator=fable band-energy (min-guarded" },
			};
			for (const Case& c : cases)
			{
				TdV2RuntimeSettings s;
				s.mode = Mode::On;
				if (std::string(c.value) == "current")
				{
					s.blindEstimatorMode = BlindEstimatorMode::FableEnergy; // prove the parser resets it
					s.fableForm = FableForm::Full;
				}
				std::string problem;
				Assert::IsTrue(ParseTdV2Settings("td_blind_estimator", c.value, s, problem), Msg("value '%s' must parse (%s)", c.value, problem.c_str()).c_str());
				Assert::IsTrue(s.blindEstimatorMode == c.mode && s.fableForm == c.form, Msg("value '%s' parsed to the wrong mode/form", c.value).c_str());
				const Config cfg = BuildTdV2Config(s, false);
				Assert::IsTrue(cfg.blindEstimatorMode == c.mode && cfg.fableForm == c.form, Msg("value '%s' not mapped into Config", c.value).c_str());
				TdCtrlIStatusInput st;
				st.settings = s;
				const std::string line = FormatTdCtrlIStatus(st);
				Assert::IsTrue(line.find(c.status) != std::string::npos, Msg("status line for '%s' lacks '%s': %s", c.value, c.status, line.c_str()).c_str());
				const Config orig = BuildTdV2Config(s, true);
				Assert::IsTrue(orig.mode == Mode::Off, L"Original pathway must force TD off whatever the estimator");
			}
			TdV2RuntimeSettings bad;
			std::string problem;
			Assert::IsFalse(ParseTdV2Settings("td_blind_estimator", "fable", bad, problem), L"an unknown value must be rejected");
			Assert::IsTrue(problem.find("current|fable_anti|fable_full|fable_min") != std::string::npos && bad.blindEstimatorMode == BlindEstimatorMode::Current,
				Msg("rejection must name the values and leave the setting untouched: %s", problem.c_str()).c_str());
			const Config def = BuildTdV2Config(TdV2RuntimeSettings{}, false);
			Assert::IsTrue(def.blindEstimatorMode == BlindEstimatorMode::Current && def.fableForm == FableForm::Antisymmetric &&
			               Config{}.blindEstimatorMode == BlindEstimatorMode::Current, L"default must stay Current");
		}

		// =====================================================================================
		// 8. Chroma (CPU): Fable -> the existing luma-weight reuse path, visibly; no luma weights -> held at received,
		//    visibly; unidentified grid -> coarse band keeps its estimator, visibly.
		// =====================================================================================
		TEST_METHOD(FableChromaTakesLumaWeightsOrHoldsVisibly)
		{
			// (a) Identified 4:2:0 + luma weights: identical to the Current-mode reuse_luma path.
			{
				ChromaScene s;
				BuildChromaScene(s, 2, 2, 8801u);
				const ChromaProcessInput in = MakeChromaInput(s, true, true, 81);
				Config cfgF = FableConfig(FableForm::Antisymmetric, kCanonicalBlockPx);
				Config cfgR = CurrentConfig(kCanonicalBlockPx);
				cfgR.chromaReuseLumaWeights = true;
				TdV2ChromaEngine eF(cfgF), eR(cfgR);
				StandInRegistry siF;
				const ChromaProcessResult rF = eF.ProcessFrame(in, &siF);
				const ChromaProcessResult rR = eR.ProcessFrame(in, nullptr);
				Assert::IsTrue(rF.fableLumaWeightsUsed && !rF.fableChromaHeld && siF.IsActive(StandInKind::FableChromaLumaWeights),
					L"Fable chroma must report the luma weights");
				Assert::IsTrue(BitIdentical(rF.outputCb, rR.outputCb) && BitIdentical(rF.outputCr, rR.outputCr),
					Msg("Fable chroma must be the existing reuse_luma path (max diff Cb %.9f Cr %.9f)",
					    MaxAbsDiff(rF.outputCb, rR.outputCb), MaxAbsDiff(rF.outputCr, rR.outputCr)).c_str());
				Assert::IsTrue(MaxAbsDiff(rF.outputCb, in.receivedCb) > 0.05, L"non-vacuity: the luma weights must change chroma");
			}
			// (b) Identified 4:2:0 without luma weights: held at received, visibly (the Current estimator would repair it).
			{
				ChromaScene s;
				BuildChromaScene(s, 2, 2, 8802u);
				const ChromaProcessInput in = MakeChromaInput(s, true, false, 82);
				TdV2ChromaEngine eF(FableConfig(FableForm::Full, kCanonicalBlockPx));
				StandInRegistry siF;
				const ChromaProcessResult rF = eF.ProcessFrame(in, &siF);
				Assert::IsTrue(rF.fableChromaHeld && siF.IsActive(StandInKind::FableChromaLumaWeightsMissing),
					L"Fable chroma without luma weights must be held visibly");
				Assert::IsTrue(BitIdentical(rF.outputCb, in.receivedCb) && BitIdentical(rF.outputCr, in.receivedCr),
					Msg("held chroma must equal received (max diff Cb %.9f Cr %.9f)",
					    MaxAbsDiff(rF.outputCb, in.receivedCb), MaxAbsDiff(rF.outputCr, in.receivedCr)).c_str());
				TdV2ChromaEngine eC(CurrentConfig(kCanonicalBlockPx));
				Assert::IsTrue(MaxAbsDiff(eC.ProcessFrame(in, nullptr).outputCb, in.receivedCb) > 0.05,
					L"control: the Current chroma estimator repairs this scene");
			}
			// (c) Unidentified grid (Branch A, coarse band): unchanged estimator, visibly.
			{
				ChromaScene s;
				BuildChromaScene(s, 1, 1, 8803u);
				const ChromaProcessInput in = MakeChromaInput(s, false, true, 83);
				TdV2ChromaEngine eF(FableConfig(FableForm::Antisymmetric, kCanonicalBlockPx));
				TdV2ChromaEngine eC(CurrentConfig(kCanonicalBlockPx));
				StandInRegistry siF;
				const ChromaProcessResult rF = eF.ProcessFrame(in, &siF);
				const ChromaProcessResult rC = eC.ProcessFrame(in, nullptr);
				Assert::IsTrue(rF.coarseBandOnly && siF.IsActive(StandInKind::FableChromaCoarseCurrent),
					L"Fable on an unidentified grid must say the coarse band keeps its estimator");
				Assert::IsTrue(BitIdentical(rF.outputCb, rC.outputCb) && BitIdentical(rF.outputCr, rC.outputCr),
					L"Branch A output must be unchanged by the Fable switch");
			}
		}

		// =====================================================================================
		// 9. CPU vs GPU parity on WARP, every form (luma, two references, Reference preset).
		// =====================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(FableCpuGpuParityWarpAllForms)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FableCpuGpuParityWarpAllForms)
		{
			WarpCtx ctx;
			const int cellPx = 16;
			DeficitScene s;
			BuildDeficitScene(s, 64, 64, cellPx, 9901u);
			for (FableForm form : kAllForms)
			{
				const Config cfg = FableConfig(form, cellPx);
				const FrameProcessInput in = TwoRefInput(s, 91);
				TdV2ReferenceEngine cpuEng(cfg);
				StandInRegistry siCpu, siGpu;
				const FrameProcessResult cpu = cpuEng.ProcessFrame(in, &siCpu);
				LumaGpuGuard g(ctx.gpu, cfg);
				const GpuProcessResult gpu = g.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &siGpu);
				Assert::IsTrue(gpu.succeeded, Msg("%s: GPU run failed: %s", FormName(form), gpu.lastError.c_str()).c_str());
				Assert::IsTrue(cpu.fableEnergyEstimatorActive && gpu.fableEnergyEstimatorActive &&
				               siCpu.IsActive(StandInKind::FableEnergyEstimatorActive) && siGpu.IsActive(StandInKind::FableEnergyEstimatorActive) &&
				               siGpu.Detail(StandInKind::FableEnergyEstimatorActive) == FormName(form),
					Msg("%s: both engines must run and name the Fable estimator", FormName(form)).c_str());
				const double dY = MaxAbsDiff(cpu.outputY, gpu.outputY);
				const double dClean = MaxAbsDiff(cpu.outputClean, gpu.outputClean);
				const double moved = MaxAbsDiff(cpu.outputClean, s.cur);
				Assert::IsTrue(moved > 0.5, Msg("%s: non-vacuity - the CPU must repair the scene (max |delta| %.4f)", FormName(form), moved).c_str());
				Assert::IsTrue(dY <= kLumaParityTol && dClean <= kLumaParityTol,
					Msg("%s: CPU/GPU parity |dY| %.6f |dClean| %.6f (tol %.4f)", FormName(form), dY, dClean, kLumaParityTol).c_str());
			}
		}

		// =====================================================================================
		// 10. Chroma GPU (WARP): Fable luma-weight path in parity with the CPU; held at received without luma weights.
		// =====================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(FableChromaGpuParityAndHoldWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FableChromaGpuParityAndHoldWarp)
		{
			WarpCtx ctx;
			const Config cfg = FableConfig(FableForm::Antisymmetric, kCanonicalBlockPx);
			ChromaScene s;
			BuildChromaScene(s, 2, 2, 8811u);
			{
				const ChromaProcessInput in = MakeChromaInput(s, true, true, 101);
				TdV2ChromaEngine cpuEng(cfg);
				ChromaGpuGuard g(ctx.gpu, cfg);
				StandInRegistry siGpu;
				const ChromaProcessResult cpu = cpuEng.ProcessFrame(in, nullptr);
				const ChromaGpuProcessResult gpu = g.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, &siGpu);
				Assert::IsTrue(gpu.succeeded, Msg("GPU chroma failed: %s", gpu.lastError.c_str()).c_str());
				Assert::IsTrue(gpu.fableLumaWeightsUsed && siGpu.IsActive(StandInKind::FableChromaLumaWeights), L"GPU chroma must report the luma weights");
				const double dCb = MaxAbsDiff(cpu.deliveredDeltaCb, gpu.deliveredDeltaCb);
				const double dCr = MaxAbsDiff(cpu.deliveredDeltaCr, gpu.deliveredDeltaCr);
				Assert::IsTrue(dCb < kChromaParityTol && dCr < kChromaParityTol,
					Msg("Fable chroma CPU/GPU parity |dCb| %.6f |dCr| %.6f (tol %.3f)", dCb, dCr, kChromaParityTol).c_str());
			}
			{
				const ChromaProcessInput in = MakeChromaInput(s, true, false, 102);
				ChromaGpuGuard g(ctx.gpu, cfg);
				StandInRegistry siGpu;
				const ChromaGpuProcessResult gpu = g.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, &siGpu);
				Assert::IsTrue(gpu.succeeded, Msg("GPU chroma (held) failed: %s", gpu.lastError.c_str()).c_str());
				Assert::IsTrue(gpu.fableChromaHeld && siGpu.IsActive(StandInKind::FableChromaLumaWeightsMissing), L"GPU chroma must be held visibly");
				double maxDelta = 0.0;
				for (double v : gpu.deliveredDeltaCb.v) maxDelta = (std::max)(maxDelta, std::fabs(v));
				for (double v : gpu.deliveredDeltaCr.v) maxDelta = (std::max)(maxDelta, std::fabs(v));
				Assert::IsTrue(maxDelta == 0.0, Msg("held GPU chroma must leave received untouched (max |delta| %.9f)", maxDelta).c_str());
			}
		}
	};
}
}
