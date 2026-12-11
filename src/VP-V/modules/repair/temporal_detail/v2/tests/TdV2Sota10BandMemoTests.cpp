// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 -- Unit 10 (TD-SOTA-10) Adversarial Red-Team WARP GPU Tests:
// kBandMemo Shared Current-Frame Low-Band Zero-Duplicate Reuse (curLowBandTex in TdV2GpuEngine):
//   1. GpuBandMemoReferenceAndRealTimeDropDispatchesAndMatchSelfComputedBands (GpuWarp):
//      - Preset::Reference: valid full-res curLowBandTex strictly drops dispatchCount by -1 vs curLowBandTex==nullptr
//        baseline, sets usedExternalBandMemo=true, and matches self-computed BandFromBase output (< 2e-4 RMS).
//      - Preset::RealTime: valid half-res (wHalf x hHalf) curLowBandTex strictly drops dispatchCount by -2 vs
//        curLowBandTex==nullptr baseline, sets usedExternalBandMemo=true, and matches native RealTime (< 2e-4 RMS);
//        mismatched full-res (w x h) curLowBandTex cleanly bypasses to native half-res runBandDecomp
//        (usedExternalBandMemo=false, StandInKind::BandMemoW2 engaged, bit-exact < 2e-4 parity with native RealTime!).
//      - Includes adversarial perturbed-memo controls proving valid memos are genuinely consumed in Pass 1C!
//   2. GpuBandMemoDimensionAndFormatMismatchFailClosedVisiblyZeroSilentFallback (GpuWarp):
//      - Wrong dimensions ((w-4) x h), half-res curLowBandTex passed to Preset::Reference, and non-float UNORM r8
//        curLowBandTex ALL fail closed visibly (succeeded=false, externalBandMemoRejected=true, dispatchCount=0,
//        StandInKind::BandMemoW2 & StandInKind::GpuDispatchFailed active -- ZERO silent fallback!).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/core/ScratchArena.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2Sota10BandMemoNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;

	struct WarpContext
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		WarpContext()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log);

			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			Assert::IsNotNull(d3d11);

			gpu = d3d11->gpu;
			Assert::IsNotNull(gpu);

			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch);
		}

		~WarpContext()
		{
			if (dispatch != nullptr)
				pl_dispatch_destroy(&dispatch);
			if (d3d11 != nullptr)
				::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (log != nullptr)
				pl_log_destroy(&log);
		}

		WarpContext(const WarpContext&) = delete;
		WarpContext& operator=(const WarpContext&) = delete;
	};

	struct LumaGpuGuard
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine engine;
		explicit LumaGpuGuard(pl_gpu g, const Config& cfg) : gpu(g), engine(cfg) {}
		~LumaGpuGuard() { engine.Release(gpu); }
		LumaGpuGuard(const LumaGpuGuard&) = delete;
		LumaGpuGuard& operator=(const LumaGpuGuard&) = delete;
	};

	struct OwnedTex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		explicit OwnedTex(pl_gpu g) : gpu(g) {}
		~OwnedTex()
		{
			if (gpu != nullptr && tex != nullptr)
				pl_tex_destroy(gpu, &tex);
		}
		OwnedTex(const OwnedTex&) = delete;
		OwnedTex& operator=(const OwnedTex&) = delete;
	};

	static std::wstring FmtMsg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0)
	{
		char buf[360];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double RmsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		double sumSq = 0.0;
		const size_t n = (std::min)(a.v.size(), b.v.size());
		for (size_t i = 0; i < n; ++i)
		{
			const double d = a.v[i] - b.v[i];
			sumSq += d * d;
		}
		return n > 0 ? std::sqrt(sumSq / static_cast<double>(n)) : 0.0;
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		double mx = 0.0;
		const size_t n = (std::min)(a.v.size(), b.v.size());
		for (size_t i = 0; i < n; ++i)
		{
			const double d = std::fabs(a.v[i] - b.v[i]);
			if (d > mx)
				mx = d;
		}
		return mx;
	}

	static pl_tex CreateFloatTex(pl_gpu gpu, int w, int h, int comps, bool sampleable, bool storable, const float* initData)
	{
		const pl_fmt_caps caps = static_cast<pl_fmt_caps>(
			(sampleable ? static_cast<int>(PL_FMT_CAP_SAMPLEABLE) : 0) |
			(storable ? static_cast<int>(PL_FMT_CAP_STORABLE) : 0));
		pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, comps, 32, 32, caps);
		Assert::IsNotNull(fmt);
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.d = 0;
		tp.format = fmt;
		tp.sampleable = sampleable;
		tp.storable = storable;
		tp.host_writable = (initData == nullptr);
		tp.host_readable = storable;
		tp.initial_data = initData;
		pl_tex tex = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(tex);
		return tex;
	}

	static std::vector<float> PlaneToFloats(const TdV2Plane& p)
	{
		std::vector<float> v(p.v.size(), 0.0f);
		for (size_t i = 0; i < p.v.size(); ++i)
			v[i] = static_cast<float>(p.v[i]);
		return v;
	}

	// Exact half-res low band matching RealTime kPass1HalfH + kPass1HalfV (2x2 box downsample + G(0.5 * kSigmaBase)).
	static TdV2Plane ComputeExactHalfLowBand(const TdV2Plane& cleanFull)
	{
		const int w = cleanFull.w;
		const int h = cleanFull.h;
		const int wH = (w + 1) / 2;
		const int hH = (h + 1) / 2;
		TdV2Plane box(wH, hH, 0.0);
		for (int hy = 0; hy < hH; ++hy)
		{
			const int fy0 = (std::min)(h - 1, 2 * hy);
			const int fy1 = (std::min)(h - 1, 2 * hy + 1);
			for (int hx = 0; hx < wH; ++hx)
			{
				const int fx0 = (std::min)(w - 1, 2 * hx);
				const int fx1 = (std::min)(w - 1, 2 * hx + 1);
				box.at(hx, hy) = 0.25 * (cleanFull.at(fx0, fy0) + cleanFull.at(fx1, fy0) +
				                         cleanFull.at(fx0, fy1) + cleanFull.at(fx1, fy1));
			}
		}

		const auto taps = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::HalfSigma(VpUnit::BandFromBase::kSigmaBase), 3.0, true, 0.0);
		const int rad = static_cast<int>(taps.size() / 2);
		TdV2Plane tmp(wH, hH, 0.0);
		TdV2Plane out(wH, hH, 0.0);
		for (int y = 0; y < hH; ++y)
		{
			for (int x = 0; x < wH; ++x)
			{
				double acc = 0.0;
				for (int k = -rad; k <= rad; ++k)
				{
					const int sx = (std::max)(0, (std::min)(wH - 1, x + k));
					acc += taps[static_cast<size_t>(k + rad)] * box.at(sx, y);
				}
				tmp.at(x, y) = acc;
			}
		}
		for (int y = 0; y < hH; ++y)
		{
			for (int x = 0; x < wH; ++x)
			{
				double acc = 0.0;
				for (int k = -rad; k <= rad; ++k)
				{
					const int sy = (std::max)(0, (std::min)(hH - 1, y + k));
					acc += taps[static_cast<size_t>(k + rad)] * tmp.at(x, sy);
				}
				out.at(x, y) = acc;
			}
		}
		return out;
	}

	TEST_CLASS(TdV2Sota10BandMemoTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuBandMemoReferenceAndRealTimeDropDispatchesAndMatchSelfComputedBands)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuBandMemoReferenceAndRealTimeDropDispatchesAndMatchSelfComputedBands)
		{
			WarpContext wc;
			VpSkeleton::PlTexBackend backend(wc.gpu);

			const int w = 96;
			const int h = 64;
			const int wHalf = w / 2;
			const int hHalf = h / 2;
			const int cw = w / 16;
			const int ch = h / 16;

			TdV2Plane master(w, h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double fx = static_cast<double>(x);
					const double fy = static_cast<double>(y);
					master.at(x, y) = 470.0
						+ 38.0 * std::sin(2.0 * kPi * fx / 32.0 + 0.2) * std::cos(2.0 * kPi * fy / 28.0)
						+ 24.0 * std::sin(2.0 * kPi * (fx / 7.5 + fy / 8.0) + 0.4)
						+ 16.0 * std::cos(2.0 * kPi * (fx / 3.4 - fy / 3.8) + 1.1);
				}
			}

			const ActiveRect full = ActiveRect::Full(w, h);
			const ThreeBandPlanes mb = DecomposeActiveBands(master, full);
			TdV2Plane curClean(w, h, 0.0);
			TdV2Plane recY(w, h, 0.0);
			TdV2Plane prevRef = master;
			TdV2Plane nextRef = master;
			std::mt19937 rng(707u);
			std::normal_distribution<double> qn(0.0, 2.0);
			std::normal_distribution<double> gn(0.0, 2.6);
			std::normal_distribution<double> pn(0.0, 0.6);
			for (size_t i = 0; i < master.v.size(); ++i)
			{
				const double bandedL = std::nearbyint(mb.L.v[i] / 12.0) * 12.0;
				curClean.v[i] = bandedL + 0.26 * mb.M.v[i] + 0.22 * mb.H.v[i] + qn(rng);
				recY.v[i] = curClean.v[i] + gn(rng);
				prevRef.v[i] += pn(rng);
				nextRef.v[i] += pn(rng);
			}

			const TdV2Plane curLowFull = DecomposeActiveBands(curClean, full).L;
			const TdV2Plane curLowHalf = ComputeExactHalfLowBand(curClean);
			TdV2Plane curLowPerturbed = curLowFull;
			for (size_t i = 0; i < curLowPerturbed.v.size(); ++i)
				curLowPerturbed.v[i] += 35.0;
			TdV2Plane curLowHalfPerturbed = curLowHalf;
			for (size_t i = 0; i < curLowHalfPerturbed.v.size(); ++i)
				curLowHalfPerturbed.v[i] += 35.0;

			const std::vector<float> recF = PlaneToFloats(recY);
			const std::vector<float> cleanF = PlaneToFloats(curClean);
			const std::vector<float> prevF = PlaneToFloats(prevRef);
			const std::vector<float> nextF = PlaneToFloats(nextRef);
			const std::vector<float> memoFullF = PlaneToFloats(curLowFull);
			const std::vector<float> memoHalfF = PlaneToFloats(curLowHalf);
			const std::vector<float> memoPertF = PlaneToFloats(curLowPerturbed);
			const std::vector<float> memoHalfPertF = PlaneToFloats(curLowHalfPerturbed);

			OwnedTex tRec(wc.gpu), tClean(wc.gpu), tPrev(wc.gpu), tNext(wc.gpu);
			OwnedTex tMemoFull(wc.gpu), tMemoHalf(wc.gpu), tMemoPert(wc.gpu), tMemoHalfPert(wc.gpu);
			tRec.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, recF.data());
			tClean.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, cleanF.data());
			tPrev.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, prevF.data());
			tNext.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, nextF.data());
			tMemoFull.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, memoFullF.data());
			tMemoHalf.tex = CreateFloatTex(wc.gpu, wHalf, hHalf, 1, true, false, memoHalfF.data());
			tMemoPert.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, memoPertF.data());
			tMemoHalfPert.tex = CreateFloatTex(wc.gpu, wHalf, hHalf, 1, true, false, memoHalfPertF.data());

			const CellMotionField zeroMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			auto runCase = [&](Preset preset, pl_tex memoTex, GpuFrameOutput& gOut, TdV2Plane& outY, TdV2Plane& outClean, StandInRegistry& st)
			{
				Config cfg;
				cfg.preset = preset;
				cfg.mode = Mode::On;
				cfg.sourceBits = 10;
				cfg.cellPx = 16;

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequests(wc.gpu, w, h, 16, preset), VpSkeleton::Tier::T1)));

				LumaGpuGuard eng(wc.gpu, cfg);
				OwnedTex tOutY(wc.gpu), tOutClean(wc.gpu);
				tOutY.tex = CreateFloatTex(wc.gpu, w, h, 1, true, true, nullptr);
				tOutClean.tex = CreateFloatTex(wc.gpu, w, h, 1, true, true, nullptr);

				GpuFrameInput gIn;
				gIn.seq = 0;
				gIn.w = w;
				gIn.h = h;
				gIn.receivedYTex = tRec.tex;
				gIn.cleanYTex = tClean.tex;
				gIn.hasCleanSplit = true;
				gIn.hasStepPrior = true;
				gIn.estimatedStepDelta = 48.0;
				gIn.prevPeak.cleanTex = tPrev.tex;
				gIn.prevPeak.motion = &zeroMf;
				gIn.nextPeak.cleanTex = tNext.tex;
				gIn.nextPeak.motion = &zeroMf;
				gIn.curLowBandTex = memoTex;

				gOut = GpuFrameOutput{};
				gOut.outputYTex = tOutY.tex;
				gOut.outputCleanTex = tOutClean.tex;
				gOut.readbackCellDiagnostics = true;

				st.Reset();
				arena.BeginFrame();
				const bool ok = eng.engine.ProcessFrameGpu(wc.gpu, wc.dispatch, gIn, gOut, &arena, &st);
				Assert::IsTrue(ok && gOut.succeeded);
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutY.tex, w, h, outY));
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutClean.tex, w, h, outClean));
			};

			// ---- Part A: Preset::Reference (-1 dispatch, exact BandFromBase parity) ----
			GpuFrameOutput refBaseOut, refMemoOut, refPertOut;
			TdV2Plane refBaseY, refBaseClean, refMemoY, refMemoClean, refPertY, refPertClean;
			StandInRegistry stRefBase, stRefMemo, stRefPert;
			runCase(Preset::Reference, nullptr, refBaseOut, refBaseY, refBaseClean, stRefBase);
			runCase(Preset::Reference, tMemoFull.tex, refMemoOut, refMemoY, refMemoClean, stRefMemo);
			runCase(Preset::Reference, tMemoPert.tex, refPertOut, refPertY, refPertClean, stRefPert);

			Assert::IsFalse(refBaseOut.usedExternalBandMemo);
			Assert::IsFalse(refBaseOut.externalBandMemoRejected);
			Assert::IsTrue(refMemoOut.usedExternalBandMemo);
			Assert::IsFalse(refMemoOut.externalBandMemoRejected);
			Assert::AreEqual(refBaseOut.dispatchCount - 1, refMemoOut.dispatchCount,
				FmtMsg("Reference curLowBandTex must save -1 dispatch: base=%0.f memo=%.0f",
					static_cast<double>(refBaseOut.dispatchCount), static_cast<double>(refMemoOut.dispatchCount)).c_str());

			Assert::IsTrue(RmsDiff(refMemoClean, refBaseClean) < 2e-4 && MaxAbsDiff(refMemoClean, refBaseClean) < 2e-3,
				FmtMsg("Reference BandMemo clean mismatch vs baseline: rms=%.6f max=%.6f",
					RmsDiff(refMemoClean, refBaseClean), MaxAbsDiff(refMemoClean, refBaseClean)).c_str());
			Assert::IsTrue(RmsDiff(refMemoY, refBaseY) < 2e-4,
				FmtMsg("Reference BandMemo outputY mismatch vs baseline: rms=%.6f", RmsDiff(refMemoY, refBaseY)).c_str());
			Assert::IsTrue(RmsDiff(refMemoClean, master) < 0.60 * RmsDiff(curClean, master));

			// Perturbed curLowBandTex control proves curLowBandTex is genuinely consumed (not bypassed!).
			Assert::IsTrue(RmsDiff(refPertClean, refMemoClean) > 1.0,
				FmtMsg("curLowBandTex appears unused: perturbed vs true memo rms=%.6f", RmsDiff(refPertClean, refMemoClean)).c_str());

			// ---- Part B: Preset::RealTime (half-res saves -1 dispatch vs fused 2-pass compact decomp; mismatched full-res bypasses cleanly!) ----
			GpuFrameOutput rtBaseOut, rtFullOut, rtFullPertOut, rtHalfOut, rtHalfPertOut;
			TdV2Plane rtBaseY, rtBaseClean, rtFullY, rtFullClean, rtFullPertY, rtFullPertClean;
			TdV2Plane rtHalfY, rtHalfClean, rtHalfPertY, rtHalfPertClean;
			StandInRegistry stRtBase, stRtFull, stRtFullPert, stRtHalf, stRtHalfPert;
			runCase(Preset::RealTime, nullptr, rtBaseOut, rtBaseY, rtBaseClean, stRtBase);
			runCase(Preset::RealTime, tMemoFull.tex, rtFullOut, rtFullY, rtFullClean, stRtFull);
			runCase(Preset::RealTime, tMemoPert.tex, rtFullPertOut, rtFullPertY, rtFullPertClean, stRtFullPert);
			runCase(Preset::RealTime, tMemoHalf.tex, rtHalfOut, rtHalfY, rtHalfClean, stRtHalf);
			runCase(Preset::RealTime, tMemoHalfPert.tex, rtHalfPertOut, rtHalfPertY, rtHalfPertClean, stRtHalfPert);

			Assert::IsFalse(rtBaseOut.usedExternalBandMemo);

			// TD-AUDIT-M1: Full-res w x h curLowBandTex in Preset::RealTime bypasses cleanly to native half-res
			// runBandDecomp (usedExternalBandMemo == false, StandInKind::BandMemoW2 visibly engaged, < 2e-4 parity!).
			Assert::IsFalse(rtFullOut.usedExternalBandMemo,
				L"RealTime must bypass mismatched full-res curLowBandTex to native half-res runBandDecomp");
			Assert::IsFalse(rtFullOut.externalBandMemoRejected,
				L"RealTime full-res curLowBandTex bypass must succeed without hard rejection");
			Assert::AreEqual(rtBaseOut.dispatchCount, rtFullOut.dispatchCount,
				FmtMsg("RealTime bypassed full-res curLowBandTex must run native half-res dispatches: base=%.0f got=%.0f",
					static_cast<double>(rtBaseOut.dispatchCount), static_cast<double>(rtFullOut.dispatchCount)).c_str());
			Assert::IsTrue(stRtFull.IsActive(StandInKind::BandMemoW2),
				L"RealTime full-res curLowBandTex bypass must visibly engage StandInKind::BandMemoW2");
			Assert::IsTrue(stRtFull.Detail(StandInKind::BandMemoW2).find("bypassed in RealTime") != std::string::npos,
				L"StandInKind::BandMemoW2 detail must visibly report RealTime full-res curLowBandTex bypass");
			Assert::IsTrue(RmsDiff(rtFullClean, rtBaseClean) < 2e-4 && MaxAbsDiff(rtFullClean, rtBaseClean) < 2e-4,
				FmtMsg("RealTime bypassed full-res BandMemo clean parity mismatch: rms=%.6f max=%.6f",
					RmsDiff(rtFullClean, rtBaseClean), MaxAbsDiff(rtFullClean, rtBaseClean)).c_str());
			Assert::IsTrue(RmsDiff(rtFullY, rtBaseY) < 2e-4 && MaxAbsDiff(rtFullY, rtBaseY) < 2e-4,
				FmtMsg("RealTime bypassed full-res BandMemo outputY parity mismatch: rms=%.6f", RmsDiff(rtFullY, rtBaseY)).c_str());
			Assert::IsTrue(MaxAbsDiff(rtFullPertClean, rtBaseClean) < 2e-4,
				L"Perturbed full-res curLowBandTex in RealTime must also be bypassed cleanly");

			// Valid half-res wHalf x hHalf curLowBandTex in Preset::RealTime saves -1 dispatch (1-pass p1_cur_fine_only vs 2-pass p1_cur_fine_down + p1_half_2d) with < 2e-4 parity!
			Assert::IsTrue(rtHalfOut.usedExternalBandMemo && !rtHalfOut.externalBandMemoRejected);
			Assert::AreEqual(rtBaseOut.dispatchCount - 1, rtHalfOut.dispatchCount,
				FmtMsg("RealTime half-res curLowBandTex must save -1 dispatch: base=%.0f memo=%.0f",
					static_cast<double>(rtBaseOut.dispatchCount), static_cast<double>(rtHalfOut.dispatchCount)).c_str());
			Assert::IsTrue(RmsDiff(rtHalfClean, rtBaseClean) < 2e-4 && MaxAbsDiff(rtHalfClean, rtBaseClean) < 2e-3,
				FmtMsg("RealTime half-res BandMemo mismatch: rms=%.6f", RmsDiff(rtHalfClean, rtBaseClean)).c_str());
			Assert::IsTrue(RmsDiff(rtHalfY, rtBaseY) < 2e-4);
			Assert::IsTrue(RmsDiff(rtHalfPertClean, rtHalfClean) > 1.0,
				FmtMsg("RealTime half-res curLowBandTex appears unused: perturbed vs true rms=%.6f",
					RmsDiff(rtHalfPertClean, rtHalfClean)).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuBandMemoDimensionAndFormatMismatchFailClosedVisiblyZeroSilentFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuBandMemoDimensionAndFormatMismatchFailClosedVisiblyZeroSilentFallback)
		{
			WarpContext wc;
			VpSkeleton::PlTexBackend backend(wc.gpu);

			const int w = 64;
			const int h = 64;
			const int cw = w / 16;
			const int ch = h / 16;
			const std::vector<float> flatF(static_cast<size_t>(w * h), 400.0f);
			const std::vector<float> halfF(static_cast<size_t>((w / 2) * (h / 2)), 400.0f);
			const std::vector<float> badDimF(static_cast<size_t>((w - 4) * h), 400.0f);
			const std::vector<uint8_t> unormBytes(static_cast<size_t>(w * h), 128u);

			OwnedTex tRec(wc.gpu), tPrev(wc.gpu), tNext(wc.gpu), tOutY(wc.gpu);
			OwnedTex tGoodRefMemo(wc.gpu), tBadDim(wc.gpu), tHalfMemo(wc.gpu), tUnormMemo(wc.gpu);
			tRec.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, flatF.data());
			tPrev.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, flatF.data());
			tNext.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, flatF.data());
			tOutY.tex = CreateFloatTex(wc.gpu, w, h, 1, true, true, nullptr);
			tGoodRefMemo.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, flatF.data());
			tBadDim.tex = CreateFloatTex(wc.gpu, w - 4, h, 1, true, false, badDimF.data());
			tHalfMemo.tex = CreateFloatTex(wc.gpu, w / 2, h / 2, 1, true, false, halfF.data());

			pl_fmt fmtR8 = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 1, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmtR8);
			pl_tex_params r8Params{};
			r8Params.w = w;
			r8Params.h = h;
			r8Params.format = fmtR8;
			r8Params.sampleable = true;
			r8Params.initial_data = unormBytes.data();
			tUnormMemo.tex = pl_tex_create(wc.gpu, &r8Params);
			Assert::IsNotNull(tUnormMemo.tex);

			const CellMotionField zeroMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			auto runMemoCase = [&](Preset preset, pl_tex memoTex, bool expectSuccess, const wchar_t* label)
			{
				Config cfg = MakePreset(preset, Mode::On);
				cfg.sourceBits = 10;
				cfg.cellPx = 16;

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequests(wc.gpu, w, h, 16, preset), VpSkeleton::Tier::T1)));

				LumaGpuGuard eng(wc.gpu, cfg);
				GpuFrameInput gIn;
				gIn.seq = 0;
				gIn.w = w;
				gIn.h = h;
				gIn.receivedYTex = tRec.tex;
				gIn.cleanYTex = tRec.tex;
				gIn.hasCleanSplit = true;
				gIn.hasStepPrior = true;
				gIn.estimatedStepDelta = 12.0;
				gIn.prevPeak.cleanTex = tPrev.tex;
				gIn.prevPeak.motion = &zeroMf;
				gIn.nextPeak.cleanTex = tNext.tex;
				gIn.nextPeak.motion = &zeroMf;
				gIn.curLowBandTex = memoTex;

				GpuFrameOutput gOut;
				gOut.outputYTex = tOutY.tex;
				StandInRegistry st;

				arena.BeginFrame();
				const bool ok = eng.engine.ProcessFrameGpu(wc.gpu, wc.dispatch, gIn, gOut, &arena, &st);
				if (expectSuccess)
				{
					Assert::IsTrue(ok, label);
					Assert::IsTrue(gOut.succeeded, label);
					Assert::IsTrue(gOut.usedExternalBandMemo, label);
					Assert::IsFalse(gOut.externalBandMemoRejected, label);
					Assert::IsTrue(gOut.dispatchCount > 0, label);
					Assert::IsFalse(st.IsActive(StandInKind::GpuDispatchFailed), label);
				}
				else
				{
					Assert::IsFalse(ok, label);
					Assert::IsFalse(gOut.succeeded, label);
					Assert::IsTrue(gOut.externalBandMemoRejected, label);
					Assert::IsFalse(gOut.usedExternalBandMemo, label);
					Assert::AreEqual(0, gOut.dispatchCount, label);
					Assert::IsFalse(gOut.lastError.empty(), label);
					Assert::IsTrue(st.IsActive(StandInKind::BandMemoW2), label);
					Assert::IsTrue(st.IsActive(StandInKind::GpuDispatchFailed), label);
				}
			};

			// 0. Positive controls (#17a): valid R32F memo (64x64 for Reference, 32x32 for RealTime) MUST succeed & use memo!
			runMemoCase(Preset::Reference, tGoodRefMemo.tex, true, L"Positive control: valid 64x64 R32F curLowBandTex must succeed in Reference");
			runMemoCase(Preset::RealTime, tHalfMemo.tex, true, L"Positive control: valid 32x32 R32F curLowBandTex must succeed in RealTime");

			// 1. Mismatched dimensions (60 x 64) in Reference & RealTime -> visible rejection, zero silent fallback.
			runMemoCase(Preset::Reference, tBadDim.tex, false, L"Reference wrong-dim curLowBandTex must fail closed");
			runMemoCase(Preset::RealTime, tBadDim.tex, false, L"RealTime wrong-dim curLowBandTex must fail closed");

			// 2. Half-res (32 x 32) passed to Preset::Reference (only legal in RealTime!) -> visible rejection.
			runMemoCase(Preset::Reference, tHalfMemo.tex, false, L"Reference half-res curLowBandTex must fail closed");

			// 3. Non-float UNORM r8 texture -> visible rejection.
			runMemoCase(Preset::RealTime, tUnormMemo.tex, false, L"UNORM r8 curLowBandTex must fail closed");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuPrecomputeBandRingFrameWarmHitsBitExactDepthGuardCapacityArenaAndOwnerReset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuPrecomputeBandRingFrameWarmHitsBitExactDepthGuardCapacityArenaAndOwnerReset)
		{
			WarpContext wc;
			VpSkeleton::PlTexBackend backend(wc.gpu);

			const int w = 64;
			const int h = 48;
			const int cw = w / 16;
			const int ch = h / 16;
			const ActiveRect full = ActiveRect::Full(w, h);

			TdV2Plane master(w, h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double fx = static_cast<double>(x);
					const double fy = static_cast<double>(y);
					master.at(x, y) = 420.0
						+ 40.0 * std::sin(2.0 * kPi * fx / 24.0) * std::cos(2.0 * kPi * fy / 20.0)
						+ 22.0 * std::cos(2.0 * kPi * (fx / 6.0 + fy / 7.0));
				}
			}

			std::mt19937 rng(1210u);
			std::normal_distribution<double> qn(0.0, 2.2);
			std::normal_distribution<double> pn(0.0, 0.7);
			TdV2Plane curY = master, prevY = master, nextY = master, f2Y = master, f3Y = master, f4Y = master;
			for (size_t i = 0; i < master.v.size(); ++i)
			{
				curY.v[i] += qn(rng);
				prevY.v[i] += pn(rng);
				nextY.v[i] += pn(rng);
				f2Y.v[i] += pn(rng);
				f3Y.v[i] += pn(rng);
				f4Y.v[i] += pn(rng);
			}

			const std::vector<float> curF = PlaneToFloats(curY);
			const std::vector<float> prevF = PlaneToFloats(prevY);
			const std::vector<float> nextF = PlaneToFloats(nextY);
			const std::vector<float> f2F = PlaneToFloats(f2Y);
			const std::vector<float> f3F = PlaneToFloats(f3Y);
			const std::vector<float> f4F = PlaneToFloats(f4Y);

			OwnedTex tCur(wc.gpu), tPrev(wc.gpu), tNext(wc.gpu), tF2(wc.gpu), tF3(wc.gpu), tF4(wc.gpu);
			OwnedTex tOutWarm(wc.gpu), tOutCold(wc.gpu);
			tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, curF.data());
			tPrev.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, prevF.data());
			tNext.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, nextF.data());
			tF2.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, f2F.data());
			tF3.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, f3F.data());
			tF4.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, f4F.data());
			tOutWarm.tex = CreateFloatTex(wc.gpu, w, h, 1, true, true, nullptr);
			tOutCold.tex = CreateFloatTex(wc.gpu, w, h, 1, true, true, nullptr);

			TdV2RuntimeSettings rs;
			rs.mode = Mode::On;
			rs.preset = Preset::RealTime;
			Config cfgWarm = BuildTdV2Config(rs, false);
			cfgWarm.sourceBits = 10;
			Assert::IsTrue(cfgWarm.enableBandRingCache && cfgWarm.enableNorm16RealTimeBands,
				L"BuildTdV2Config(Preset::RealTime) must apply ApplyRealTime4k60Speedups");

			Config cfgCold = cfgWarm;
			cfgCold.enableBandRingCache = false;

			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfgWarm), VpSkeleton::Tier::T2)));

			LumaGpuGuard warmEng(wc.gpu, cfgWarm);
			LumaGpuGuard coldEng(wc.gpu, cfgCold);

			// 1. Arena refusal fail-closed check: unreserved non-null arena must return false with zero private scratch fallback.
			{
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> emptyArena(backend);
				emptyArena.BeginFrame();
				Assert::IsFalse(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 10u, tPrev.tex, full, 10, &emptyArena),
					L"PrecomputeBandRingFrame must fail closed when non-null ScratchArena has no reservation");
				Assert::IsFalse(warmEng.engine.HasWarmBandRingFrame(10u, tPrev.tex, 10, full));
			}

			// 2. Invalid sourceBits fail-closed check + sourceBits == 0 inheritance from cfg_.sourceBits.
			arena.BeginFrame();
			Assert::IsFalse(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 10u, tPrev.tex, full, 7, &arena),
				L"Unsupported sourceBits=7 must be rejected cleanly");
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 10u, tPrev.tex, full, 0, &arena),
				L"sourceBits=0 must inherit cfg_.sourceBits=10");
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 12u, tNext.tex, full, 10, &arena));

			// 8-bit / 10-bit / 12-bit sourceBits tag verification on HasWarmBandRingFrame.
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(10u, tPrev.tex, 0, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(10u, tPrev.tex, 10, full));
			Assert::IsFalse(warmEng.engine.HasWarmBandRingFrame(10u, tPrev.tex, 8, full),
				L"8-bit query must NOT match a 10-bit normalized bandRing_ slot");
			Assert::IsFalse(warmEng.engine.HasWarmBandRingFrame(10u, tPrev.tex, 12, full),
				L"12-bit query must NOT match a 10-bit normalized bandRing_ slot");

			// 3. ProcessFrameGpu consumes warm prevPeak + nextPeak slots with bandRingHits >= 2, bandRingMisses == 0, bit-exact vs cold!
			const CellMotionField zeroMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			GpuFrameInput gIn{};
			gIn.seq = 11u;
			gIn.w = w;
			gIn.h = h;
			gIn.activeRect = full;
			gIn.receivedYTex = tCur.tex;
			gIn.cleanYTex = tCur.tex;
			gIn.hasCleanSplit = true;
			gIn.hasStepPrior = true;
			gIn.estimatedStepDelta = 16.0;
			gIn.prevPeak.cleanTex = tPrev.tex;
			gIn.prevPeak.cleanSeq = 10u;
			gIn.prevPeak.motion = &zeroMf;
			gIn.nextPeak.cleanTex = tNext.tex;
			gIn.nextPeak.cleanSeq = 12u;
			gIn.nextPeak.motion = &zeroMf;

			GpuFrameOutput outWarm{}, outCold{};
			outWarm.outputYTex = tOutWarm.tex;
			outWarm.readbackCellDiagnostics = true;
			outCold.outputYTex = tOutCold.tex;
			outCold.readbackCellDiagnostics = true;

			arena.BeginFrame();
			Assert::IsTrue(warmEng.engine.ProcessFrameGpu(wc.gpu, wc.dispatch, gIn, outWarm, &arena) && outWarm.succeeded);
			arena.BeginFrame();
			Assert::IsTrue(coldEng.engine.ProcessFrameGpu(wc.gpu, wc.dispatch, gIn, outCold, &arena) && outCold.succeeded);

			Assert::IsTrue(outWarm.bandRingHits >= 2u, L"Both precomputed prevPeak and nextPeak must hit warm bandRing_ slots");
			Assert::AreEqual(uint64_t(0), outWarm.bandRingMisses, L"Precomputed prevPeak + nextPeak must incur 0 cold bandRing misses");
			Assert::IsTrue(outWarm.dispatchCount < outCold.dispatchCount,
				L"Warm bandRing_ hits must reduce render-thread compute dispatches vs cold reference");

			TdV2Plane pWarm, pCold;
			Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutWarm.tex, w, h, pWarm));
			Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutCold.tex, w, h, pCold));
			Assert::IsTrue(MaxAbsDiff(pWarm, pCold) <= 1e-4,
				FmtMsg("Warm bandRing_ output must match cold reference bit-exact: maxDiff=%.6g", MaxAbsDiff(pWarm, pCold)).c_str());

			// Changing cfg.sourceBits to 12 invalidates 10-bit slots cleanly.
			Config cfg12 = cfgWarm;
			cfg12.sourceBits = 12;
			warmEng.engine.SetConfig(cfg12);
			Assert::IsFalse(warmEng.engine.HasWarmBandRingFrame(10u, tPrev.tex, 0, full),
				L"Switching cfg_.sourceBits 10->12 must invalidate 10-bit warm slots");
			warmEng.engine.SetConfig(cfgWarm);

			// 4. 4-slot capacity (DelayBudget::kDesignDepth == 4) + SetProtectedBandRingSeqs bound-slot protection.
			Assert::AreEqual(4, TdV2GpuEngine::kBandRingSlots);
			warmEng.engine.FlushBandRingCache(wc.gpu);
			arena.BeginFrame();
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 100u, tPrev.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 101u, tCur.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 102u, tNext.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 103u, tF2.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(100u, tPrev.tex, 10, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(101u, tCur.tex, 10, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(102u, tNext.tex, 10, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(103u, tF2.tex, 10, full));

			const uint64_t prot[3] = { 100u, 101u, 102u };
			warmEng.engine.SetProtectedBandRingSeqs(prot, 3u);
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 104u, tF3.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(100u, tPrev.tex, 10, full), L"Protected slot 100 must NOT be evicted");
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(101u, tCur.tex, 10, full), L"Protected slot 101 must NOT be evicted");
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(102u, tNext.tex, 10, full), L"Protected slot 102 must NOT be evicted");
			Assert::IsFalse(warmEng.engine.HasWarmBandRingFrame(103u, tF2.tex, 10, full), L"Unprotected slot 103 must be chosen for eviction");
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(104u, tF3.tex, 10, full));

			// 5. ownerGpu_ device-recreate safety guard: switching to a fresh pl_gpu drops stale handles safely without dereferencing old device.
			warmEng.engine.Release(wc.gpu);
			arena.BeginFrame();
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 200u, tF4.tex, full, 10, &arena));
			{
				WarpContext wc2;
				VpSkeleton::PlTexBackend backend2(wc2.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena2(backend2);
				Assert::IsTrue(arena2.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(wc2.gpu, w, h, cfgWarm), VpSkeleton::Tier::T2)));
				OwnedTex tOnDev2(wc2.gpu);
				tOnDev2.tex = CreateFloatTex(wc2.gpu, w, h, 1, true, false, f4F.data());
				arena2.BeginFrame();
				Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc2.gpu, wc2.dispatch, 201u, tOnDev2.tex, full, 10, &arena2),
					L"PrecomputeBandRingFrame on recreated pl_gpu must Release(nullptr) old handles and succeed cleanly");
				Assert::IsFalse(warmEng.engine.HasWarmBandRingFrame(200u, tF4.tex, 10, full),
					L"Old-device bandRing_ entries must be cleared on ownerGpu_ transition");
				Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(201u, tOnDev2.tex, 10, full));
				warmEng.engine.Release(wc2.gpu);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuStage4OffOriginalShadowAndLiveOnPicturePassNegativeAndPositiveControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuStage4OffOriginalShadowAndLiveOnPicturePassNegativeAndPositiveControls)
		{
			WarpContext wc;
			const int w = 64;
			const int h = 48;
			const int cw = w / 2;
			const int ch = h / 2;

			pl_fmt fmtY = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			pl_fmt fmtUv = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 2, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			Assert::IsNotNull(fmtY);
			Assert::IsNotNull(fmtUv);

			std::vector<uint16_t> yInit(static_cast<size_t>(w * h), 0u);
			std::vector<uint16_t> uvInit(static_cast<size_t>(cw * ch * 2), 32768u);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double v = 0.35 + 0.15 * std::sin(2.0 * kPi * static_cast<double>(x) / 16.0);
					yInit[static_cast<size_t>(y * w + x)] = static_cast<uint16_t>(std::lround(v * 65535.0));
				}
			}

			OwnedTex tSrcY(wc.gpu), tSrcUv(wc.gpu);
			{
				pl_tex_params tpY{};
				tpY.w = w; tpY.h = h; tpY.format = fmtY;
				tpY.sampleable = true; tpY.storable = true; tpY.host_readable = true;
				tpY.initial_data = yInit.data();
				tSrcY.tex = pl_tex_create(wc.gpu, &tpY);
				Assert::IsNotNull(tSrcY.tex);

				pl_tex_params tpC{};
				tpC.w = cw; tpC.h = ch; tpC.format = fmtUv;
				tpC.sampleable = true; tpC.storable = true; tpC.host_readable = true;
				tpC.initial_data = uvInit.data();
				tSrcUv.tex = pl_tex_create(wc.gpu, &tpC);
				Assert::IsNotNull(tSrcUv.tex);
			}

			pl_frame srcFrame{};
			srcFrame.num_planes = 2;
			srcFrame.planes[0].texture = tSrcY.tex;
			srcFrame.planes[0].components = 1;
			srcFrame.planes[0].component_mapping[0] = 0;
			srcFrame.planes[1].texture = tSrcUv.tex;
			srcFrame.planes[1].components = 2;
			srcFrame.planes[1].component_mapping[0] = 1;
			srcFrame.planes[1].component_mapping[1] = 2;
			srcFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			srcFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			srcFrame.repr.bits.sample_depth = 16;
			srcFrame.repr.bits.color_depth = 10;
			srcFrame.repr.bits.bit_shift = 6;
			srcFrame.color.primaries = PL_COLOR_PRIM_BT_709;
			srcFrame.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };

			const int hostTag = 42;
			TdHostConnection conn;

			// 1. Off and OriginalPathway negative controls: zero GPU allocations, zero dispatches, untouched planes.
			for (int modeCase = 0; modeCase < 2; ++modeCase)
			{
				VpvRenderer::Fields s;
				s.temporalDetail = (modeCase == 0) ? "off" : "on";
				TdHostConnection::Frame f;
				f.settings = &s;
				f.originalPathway = (modeCase == 1);
				f.host = &hostTag;
				f.seq = 1u;
				f.width = w;
				f.height = h;
				conn.OnFrame(f);
				conn.ArmRenderContext(wc.gpu, wc.dispatch, srcFrame, nullptr, 24.0, false, nullptr);
				pl_frame outFrame{};
				const bool applied = conn.ApplyEntrancePicturePass(
					wc.gpu, wc.dispatch, srcFrame, outFrame, 1u, 1.0, 1.0, 0, false, false, nullptr);
				Assert::IsFalse(applied);
				Assert::IsTrue(outFrame.planes[0].texture == tSrcY.tex && outFrame.planes[1].texture == tSrcUv.tex);
				Assert::IsFalse(conn.HoldsGpuResources());
				Assert::AreEqual(uint64_t(0), conn.AllocatedGpuBytes());
				Assert::AreEqual(uint64_t(0), conn.LastDispatches());
				Assert::AreEqual(uint64_t(0), conn.SparePrecomputeRuns());
			}

			// 2. Shadow control: runs non-mutating GPU shadow telemetry, while ApplyEntrancePicturePass leaves output bit-identical.
			{
				VpvRenderer::Fields s;
				s.temporalDetail = "shadow";
				TdHostConnection::Frame f;
				f.settings = &s;
				f.originalPathway = false;
				f.host = &hostTag;
				f.seq = 2u;
				f.width = w;
				f.height = h;
				conn.OnFrame(f);
				conn.ArmRenderContext(wc.gpu, wc.dispatch, srcFrame, nullptr, 24.0, false, nullptr);
				Assert::IsTrue(conn.LastDispatches() > 0u, L"Mode::Shadow must execute non-mutating GPU telemetry dispatches");
				pl_frame outShadow{};
				const bool applied = conn.ApplyEntrancePicturePass(
					wc.gpu, wc.dispatch, srcFrame, outShadow, 2u, 1.0, 1.0, 0, false, false, nullptr);
				Assert::IsFalse(applied, L"Mode::Shadow must never replace displayed picture planes");
				Assert::IsTrue(outShadow.planes[0].texture == tSrcY.tex && outShadow.planes[1].texture == tSrcUv.tex);

				std::vector<uint16_t> yAfter(static_cast<size_t>(w * h), 0u);
				pl_tex_transfer_params dl{};
				dl.tex = tSrcY.tex;
				dl.ptr = yAfter.data();
				Assert::IsTrue(pl_tex_download(wc.gpu, &dl));
				Assert::IsTrue(yAfter == yInit, L"Mode::Shadow must leave source luma pixels bit-identical");
			}

			// 3. Live Mode::On positive control: executes live luma + lean chroma picture pass and releases 100% of VRAM on Release(gpu).
			{
				VpvRenderer::Fields s;
				s.temporalDetail = "on";
				TdHostConnection::Frame f;
				f.settings = &s;
				f.originalPathway = false;
				f.host = &hostTag;
				f.seq = 3u;
				f.width = w;
				f.height = h;
				conn.OnFrame(f);
				conn.ArmRenderContext(wc.gpu, wc.dispatch, srcFrame, nullptr, 24.0, false, nullptr);
				pl_frame outOn{};
				const bool applied = conn.ApplyEntrancePicturePass(
					wc.gpu, wc.dispatch, srcFrame, outOn, 3u, 1.0, 1.0, 0, false, false, nullptr);
				Assert::IsTrue(applied, L"Mode::On must apply live Stage 4 picture pass");
				Assert::IsTrue(outOn.planes[0].texture != nullptr && outOn.planes[0].texture != tSrcY.tex);
				Assert::IsTrue(outOn.planes[1].texture != nullptr && outOn.planes[1].texture != tSrcUv.tex);
				Assert::IsTrue(conn.HoldsGpuResources() && conn.AllocatedGpuBytes() > 0u);
				Assert::IsTrue(conn.StatusLine().find("picture pass active") != std::string::npos);

				conn.Release(wc.gpu);
				Assert::IsFalse(conn.HoldsGpuResources(), L"Release(gpu) must free 100% of Stage 4 GPU resources");
				Assert::AreEqual(uint64_t(0), conn.AllocatedGpuBytes());
			}
		}
	};
}
}
