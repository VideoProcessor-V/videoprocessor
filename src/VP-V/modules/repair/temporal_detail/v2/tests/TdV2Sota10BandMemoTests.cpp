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

#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/input/source_analysis/face/FaceMask.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2Sota10BandMemoNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;

	static bool IsLibplaceboSlowTimingNote(std::string line)
	{
		while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
			line.pop_back();
		static const std::string kSlow = "(slow!)";
		return line.compare(0, 6, "Spent ") == 0
			&& line.find(" ms ") != std::string::npos
			&& line.size() >= kSlow.size()
			&& line.compare(line.size() - kSlow.size(), kSlow.size(), kSlow) == 0;
	}

	struct WarpContext
	{
		std::string capturedLog;
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
		{
			if (priv != nullptr && msg != nullptr && level <= PL_LOG_WARN)
			{
				auto* self = static_cast<WarpContext*>(priv);
				if (self->capturedLog.size() < 65536u)
				{
					self->capturedLog += msg;
					self->capturedLog += "\n";
				}
			}
		}

		WarpContext()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &WarpContext::OnPlLog;
			lp.log_priv = this;
			log = pl_log_create(PL_API_VER, &lp);
			if (log == nullptr)
				return;

			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			if (d3d11 == nullptr)
				return;

			gpu = d3d11->gpu;
			if (gpu == nullptr)
				return;

			dispatch = pl_dispatch_create(log, gpu);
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

		void AssertReady() const
		{
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");
			Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP");
			Assert::IsNotNull(gpu, L"pl_d3d11->gpu is null");
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
		}

		void AssertCleanLog(const char* context = nullptr) const
		{
			std::string remaining;
			size_t pos = 0;
			while (pos < capturedLog.size())
			{
				size_t nl = capturedLog.find('\n', pos);
				if (nl == std::string::npos)
					nl = capturedLog.size();
				std::string line = capturedLog.substr(pos, nl - pos);
				pos = (nl < capturedLog.size()) ? (nl + 1) : nl;
				if (!line.empty() && !IsLibplaceboSlowTimingNote(line))
				{
					remaining += line;
					remaining += "\n";
				}
			}
			if (!remaining.empty())
			{
				const std::string msg = (context != nullptr ? (std::string(context) + ": ") : std::string())
					+ "libplacebo logged warning/error:\n" + remaining;
				Assert::Fail(std::wstring(msg.begin(), msg.end()).c_str());
			}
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
			wc.AssertReady();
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
			wc.AssertCleanLog("GpuBandMemoReferenceAndRealTimeDropDispatchesAndMatchSelfComputedBands");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuBandMemoDimensionAndFormatMismatchFailClosedVisiblyZeroSilentFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuBandMemoDimensionAndFormatMismatchFailClosedVisiblyZeroSilentFallback)
		{
			WarpContext wc;
			wc.AssertReady();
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
			wc.AssertCleanLog("GpuBandMemoDimensionAndFormatMismatchFailClosedVisiblyZeroSilentFallback");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuPrecomputeBandRingFrameWarmHitsBitExactDepthGuardCapacityArenaAndOwnerReset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuPrecomputeBandRingFrameWarmHitsBitExactDepthGuardCapacityArenaAndOwnerReset)
		{
			WarpContext wc;
			wc.AssertReady();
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
			TdV2Plane curY = master, prevY = master, nextY = master, f2Y = master, f3Y = master, f4Y = master, f5Y = master, f6Y = master;
			for (size_t i = 0; i < master.v.size(); ++i)
			{
				curY.v[i] += qn(rng);
				prevY.v[i] += pn(rng);
				nextY.v[i] += pn(rng);
				f2Y.v[i] += pn(rng);
				f3Y.v[i] += pn(rng);
				f4Y.v[i] += pn(rng);
				f5Y.v[i] += pn(rng);
				f6Y.v[i] += pn(rng);
			}

			const std::vector<float> curF = PlaneToFloats(curY);
			const std::vector<float> prevF = PlaneToFloats(prevY);
			const std::vector<float> nextF = PlaneToFloats(nextY);
			const std::vector<float> f2F = PlaneToFloats(f2Y);
			const std::vector<float> f3F = PlaneToFloats(f3Y);
			const std::vector<float> f4F = PlaneToFloats(f4Y);
			const std::vector<float> f5F = PlaneToFloats(f5Y);
			const std::vector<float> f6F = PlaneToFloats(f6Y);

			OwnedTex tCur(wc.gpu), tPrev(wc.gpu), tNext(wc.gpu), tF2(wc.gpu), tF3(wc.gpu), tF4(wc.gpu), tF5(wc.gpu), tF6(wc.gpu);
			OwnedTex tOutWarm(wc.gpu), tOutCold(wc.gpu);
			tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, curF.data());
			tPrev.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, prevF.data());
			tNext.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, nextF.data());
			tF2.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, f2F.data());
			tF3.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, f3F.data());
			tF4.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, f4F.data());
			tF5.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, f5F.data());
			tF6.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, f6F.data());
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

			// 4. 6-slot capacity (DelayBudget::kDesignDepth + 2 == 6) + SetProtectedBandRingSeqs bound-slot protection.
			Assert::AreEqual(6, TdV2GpuEngine::kBandRingSlots);
			warmEng.engine.FlushBandRingCache(wc.gpu);
			arena.BeginFrame();
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 100u, tPrev.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 101u, tCur.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 102u, tNext.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 103u, tF2.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 104u, tF3.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 105u, tF5.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(100u, tPrev.tex, 10, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(101u, tCur.tex, 10, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(102u, tNext.tex, 10, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(103u, tF2.tex, 10, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(104u, tF3.tex, 10, full));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(105u, tF5.tex, 10, full));

			const uint64_t prot[3] = { 100u, 101u, 102u };
			warmEng.engine.SetProtectedBandRingSeqs(prot, 3u);
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 106u, tF6.tex, full, 10, &arena));
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(100u, tPrev.tex, 10, full), L"Protected slot 100 must NOT be evicted");
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(101u, tCur.tex, 10, full), L"Protected slot 101 must NOT be evicted");
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(102u, tNext.tex, 10, full), L"Protected slot 102 must NOT be evicted");
			Assert::IsFalse(warmEng.engine.HasWarmBandRingFrame(103u, tF2.tex, 10, full), L"Oldest unprotected slot 103 must be chosen for eviction");
			Assert::IsTrue(warmEng.engine.HasWarmBandRingFrame(106u, tF6.tex, 10, full));

			// 5. ownerGpu_ device-recreate safety guard: switching to a fresh pl_gpu drops stale handles safely without dereferencing old device.
			warmEng.engine.Release(wc.gpu);
			arena.BeginFrame();
			Assert::IsTrue(warmEng.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 200u, tF4.tex, full, 10, &arena));
			{
				WarpContext wc2;
				wc2.AssertReady();
				struct Dev2ReleaseGuard { pl_gpu g; TdV2GpuEngine& e; ~Dev2ReleaseGuard() { e.Release(g); } } dev2Release{ wc2.gpu, warmEng.engine };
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
				wc2.AssertCleanLog("GpuPrecomputeBandRingFrameWarmHitsBitExactDepthGuardCapacityArenaAndOwnerReset_dev2");
			}
			wc.AssertCleanLog("GpuPrecomputeBandRingFrameWarmHitsBitExactDepthGuardCapacityArenaAndOwnerReset");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuStage4OffOriginalShadowAndLiveOnPicturePassNegativeAndPositiveControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuStage4OffOriginalShadowAndLiveOnPicturePassNegativeAndPositiveControls)
		{
			WarpContext wc;
			wc.AssertReady();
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

			struct TdHostGpuGuard
			{
				pl_gpu gpu = nullptr;
				TdHostConnection conn;
				explicit TdHostGpuGuard(pl_gpu g) : gpu(g) {}
				~TdHostGpuGuard() { conn.Release(gpu); }
			} hostGuard(wc.gpu);
			const int hostTag = 42;
			TdHostConnection& conn = hostGuard.conn;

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

			// 3. Live Mode::On multi-frame non-zero VerifiedField (+2, -1, conf=0.95, sad=180) pixel-readback RMS reduction
			//    AND perPictureOnly phasePicture non-aliasing check!
			{
				struct FakeLiveVectorEngine final : public VpMotion::IVectorEngine
				{
					pl_tex bwdTex = nullptr;
					int gw = 0, gh = 0;
					uint64_t LatestVerifiedFieldSeq() const override { return 4u; }
					uint64_t FieldEra() const override { return 1u; }
					bool FieldOf(uint64_t seq, VpMotion::VerifiedField& out) const override
					{
						if (seq < 2u || bwdTex == nullptr)
							return false;
						out = VpMotion::VerifiedField{};
						out.seq = seq;
						out.pairFrom = seq - 1u;
						out.pairTo = seq;
						out.bwd = bwdTex; // B -> A = t -> t-1 directly (+2, -1 px)
						out.gridW = gw;
						out.gridH = gh;
						out.blockSize = 16;
						out.scaleToSourcePx = 1.0f;
						return true;
					}
					float FieldScale() const override { return 1.0f; }
					bool GlobalFromEngine() const override { return false; }
					bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
					bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
					bool FlowIsCpuResident() const override { return false; }
					bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
					void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
				};

				struct SimpleStepProducts final : public ITdSharedProducts
				{
					bool ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal) override
					{
						causal = false;
						std::memset(&rec, 0, sizeof(rec));
						rec.unit = QualityPattern::kUnitVersion;
						rec.validityBits = QualityPattern::kValidRole | QualityPattern::kValidScore | QualityPattern::kValidRank;
						rec.seq = seq;
						rec.role = static_cast<uint8_t>((seq == 3u) ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference);
						rec.peakValley = static_cast<uint8_t>((seq == 3u) ? QualityPattern::PeakValley::Peak : QualityPattern::PeakValley::Valley);
						rec.score = (seq == 3u) ? 0.95f : 0.35f;
						rec.SetBitDepthForensics((seq == 3u) ? 2.0f : 18.0f, 0u);
						return true;
					}
					bool ReadP16(uint64_t, VpUnit::CodingEvidence::SummaryEntry&) override { return false; }
					bool ReadFocus(uint64_t, std::vector<uint8_t>&) override { return false; }
					bool ReadFace(uint64_t, std::vector<uint8_t>&) override { return false; }
				} stepProducts;

				auto evalPatternCode = [&](double px, double py) -> double
				{
					return 420.0 +
						22.0 * std::sin(2.0 * kPi * px / 12.0) * std::cos(2.0 * kPi * py / 12.0) +
						12.0 * std::cos(2.0 * kPi * (px + py) / 24.0);
				};
				// Frame 3 (prevPeak) is shifted so Frame 4 at (x, y) aligns with Frame 3 at (x + 2, y - 1)!
				// Valley Frame 4 degrades L+M coding detail via 7x7 box blur (realistic intra/inter dead-zone loss,
				// recoverable when hasCleanSplit == false preserves the fine band untouched for grain safety).
				std::vector<uint16_t> yPeak3(static_cast<size_t>(w * h), 0u);
				std::vector<uint16_t> yTrue4(static_cast<size_t>(w * h), 0u);
				std::vector<uint16_t> yDegraded4(static_cast<size_t>(w * h), 0u);
				std::vector<uint16_t> yInterpPhase4(static_cast<size_t>(w * h), 0u);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const size_t idx = static_cast<size_t>(y * w + x);
						const double c3 = evalPatternCode(static_cast<double>(x - 2), static_cast<double>(y + 1));
						const double c4 = evalPatternCode(static_cast<double>(x), static_cast<double>(y));
						double blurSum = 0.0;
						for (int dy = -3; dy <= 3; ++dy)
							for (int dx = -3; dx <= 3; ++dx)
								blurSum += evalPatternCode(static_cast<double>(x + dx), static_cast<double>(y + dy));
						const double d4 = (std::max)(64.0, (std::min)(940.0, blurSum / 49.0));
						yPeak3[idx] = static_cast<uint16_t>(std::lround(c3 * 64.0));
						yTrue4[idx] = static_cast<uint16_t>(std::lround(c4 * 64.0));
						yDegraded4[idx] = static_cast<uint16_t>(std::lround(d4 * 64.0));
						yInterpPhase4[idx] = static_cast<uint16_t>(std::lround(760.0 * 64.0)); // distinct synthetic phasePicture luma
					}
				}

				OwnedTex tY3(wc.gpu), tY4(wc.gpu), tYPhase4(wc.gpu), tMvBwd(wc.gpu);
				{
					pl_tex_params tp{};
					tp.w = w; tp.h = h; tp.format = fmtY;
					tp.sampleable = true; tp.storable = true; tp.host_readable = true;
					tp.initial_data = yPeak3.data();
					tY3.tex = pl_tex_create(wc.gpu, &tp);
					tp.initial_data = yDegraded4.data();
					tY4.tex = pl_tex_create(wc.gpu, &tp);
					tp.initial_data = yInterpPhase4.data();
					tYPhase4.tex = pl_tex_create(wc.gpu, &tp);
					Assert::IsTrue(tY3.tex != nullptr && tY4.tex != nullptr && tYPhase4.tex != nullptr);

					const int mgw = (w + 15) / 16;
					const int mgh = (h + 15) / 16;
					std::vector<float> mvInit(static_cast<size_t>(mgw * mgh * 4), 0.0f);
					for (int i = 0; i < mgw * mgh; ++i)
					{
						mvInit[static_cast<size_t>(i * 4 + 0)] = 2.0f;   // vx = +2 px (t=4 -> t=3)
						mvInit[static_cast<size_t>(i * 4 + 1)] = -1.0f;  // vy = -1 px
						mvInit[static_cast<size_t>(i * 4 + 2)] = 0.95f;  // PROD-01: trust = 0.95 -> non-zero motion gate!
						mvInit[static_cast<size_t>(i * 4 + 3)] = 180.0f; // PROD-01: 8-bit block SAD=180 MUST NOT zero gate as FB error!
					}
					tMvBwd.tex = CreateFloatTex(wc.gpu, mgw, mgh, 4, true, false, mvInit.data());
					Assert::IsNotNull(tMvBwd.tex);
				}

				FakeLiveVectorEngine vecEng;
				vecEng.bwdTex = tMvBwd.tex;
				vecEng.gw = (w + 15) / 16;
				vecEng.gh = (h + 15) / 16;

				pl_frame frame3 = srcFrame;
				frame3.planes[0].texture = tY3.tex;
				pl_frame frame4 = srcFrame;
				frame4.planes[0].texture = tY4.tex;
				pl_frame framePhase4 = srcFrame;
				framePhase4.planes[0].texture = tYPhase4.tex;

				VpvRenderer::Fields s;
				s.temporalDetail = "on";

				// Frame 3: prime codeRing + carry history with clean peak.
				TdHostConnection::Frame f3;
				f3.settings = &s;
				f3.host = &hostTag;
				f3.seq = 3u;
				f3.width = w;
				f3.height = h;
				f3.products = &stepProducts;
				conn.OnFrame(f3);
				conn.ArmRenderContext(wc.gpu, wc.dispatch, frame3, &vecEng, 24.0, false, nullptr);
				pl_frame out3{};
				Assert::IsTrue(conn.ApplyEntrancePicturePass(
					wc.gpu, wc.dispatch, frame3, out3, 3u, 1.0, 1.0, 0, false, false, nullptr));
				Assert::IsTrue(conn.HasProcessedMainHistory(3u));

				// Frame 4: degraded valley with non-zero (+2, -1) VerifiedField motion + SAD=180.
				TdHostConnection::Frame f4 = f3;
				f4.seq = 4u;
				conn.OnFrame(f4);
				conn.ArmRenderContext(wc.gpu, wc.dispatch, frame4, &vecEng, 24.0, false, nullptr);
				pl_frame out4{};
				Assert::IsTrue(conn.ApplyEntrancePicturePass(
					wc.gpu, wc.dispatch, frame4, out4, 4u, 1.0, 1.0, 0, false, false, nullptr));
				Assert::IsTrue(out4.planes[0].texture != nullptr && out4.planes[0].texture != tY4.tex);
				Assert::IsTrue(out4.planes[1].texture != nullptr && out4.planes[1].texture != tSrcUv.tex);

				// PROD-02: Subsequent interpolated phasePicture pass (perPictureOnly = true, seq = 4) MUST NOT alias Frame 4's raw codeRing luma!
				pl_frame outPhase4{};
				Assert::IsTrue(conn.ApplyEntrancePicturePass(
					wc.gpu, wc.dispatch, framePhase4, outPhase4, 4u, 1.0, 1.0, 1, false, true, nullptr));
				std::vector<uint16_t> yPhaseOut(static_cast<size_t>(w * h), 0u);
				{
					pl_fmt hostR16 = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 1, 16, 16,
						static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_BLITTABLE));
					OwnedTex readTex(wc.gpu);
					pl_tex_params rtp{};
					rtp.w = w; rtp.h = h; rtp.format = hostR16 ? hostR16 : outPhase4.planes[0].texture->params.format;
					rtp.blit_dst = true; rtp.host_readable = true;
					readTex.tex = pl_tex_create(wc.gpu, &rtp);
					Assert::IsNotNull(readTex.tex);
					pl_tex_blit_params bp{};
					bp.src = outPhase4.planes[0].texture;
					bp.dst = readTex.tex;
					bp.src_rc = { 0, 0, 0, w, h, 1 };
					bp.dst_rc = { 0, 0, 0, w, h, 1 };
					pl_tex_blit(wc.gpu, &bp);
					pl_tex_transfer_params dl{};
					dl.tex = readTex.tex;
					dl.ptr = yPhaseOut.data();
					Assert::IsTrue(pl_tex_download(wc.gpu, &dl));
				}
				const double phaseCenterCode = static_cast<double>(yPhaseOut[static_cast<size_t>((h / 2) * w + (w / 2))]) / 64.0;
				Assert::IsTrue(std::fabs(phaseCenterCode - 760.0) <= 1.0,
					FmtMsg("PROD-02: phasePicture perPictureOnly aliased Frame A luma instead of its own 760-code plane (got %.2f)", phaseCenterCode).c_str());

				// Download Frame 4 main output and prove real interior pixel RMS error reduction (< 0.85 * input RMS error)!
				std::vector<uint16_t> yMainOut4(static_cast<size_t>(w * h), 0u);
				{
					pl_fmt hostR16 = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 1, 16, 16,
						static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_BLITTABLE));
					OwnedTex readTex(wc.gpu);
					pl_tex_params rtp{};
					rtp.w = w; rtp.h = h; rtp.format = hostR16 ? hostR16 : out4.planes[0].texture->params.format;
					rtp.blit_dst = true; rtp.host_readable = true;
					readTex.tex = pl_tex_create(wc.gpu, &rtp);
					Assert::IsNotNull(readTex.tex);
					pl_tex_blit_params bp{};
					bp.src = out4.planes[0].texture;
					bp.dst = readTex.tex;
					bp.src_rc = { 0, 0, 0, w, h, 1 };
					bp.dst_rc = { 0, 0, 0, w, h, 1 };
					pl_tex_blit(wc.gpu, &bp);
					pl_tex_transfer_params dl{};
					dl.tex = readTex.tex;
					dl.ptr = yMainOut4.data();
					Assert::IsTrue(pl_tex_download(wc.gpu, &dl));
				}

				double seIn = 0.0, seOut = 0.0;
				int cnt = 0;
				for (int y = 6; y < h - 6; ++y)
				{
					for (int x = 6; x < w - 6; ++x)
					{
						const size_t idx = static_cast<size_t>(y * w + x);
						const double gt = static_cast<double>(yTrue4[idx]) / 64.0;
						const double din = static_cast<double>(yDegraded4[idx]) / 64.0 - gt;
						const double dout = static_cast<double>(yMainOut4[idx]) / 64.0 - gt;
						seIn += din * din;
						seOut += dout * dout;
						++cnt;
					}
				}
				const double rmsIn = std::sqrt(seIn / cnt);
				const double rmsOut = std::sqrt(seOut / cnt);
				Assert::IsTrue(rmsOut < 0.85 * rmsIn,
					FmtMsg("PROD-01: Live Stage 4 non-zero motion failed to reduce RMS error (rmsIn=%.3f, rmsOut=%.3f)", rmsIn, rmsOut).c_str());
				Assert::IsTrue(conn.HoldsGpuResources() && conn.AllocatedGpuBytes() > 0u);
				Assert::IsTrue(conn.StatusLine().find("picture pass active") != std::string::npos);

				conn.Release(wc.gpu);
				Assert::IsFalse(conn.HoldsGpuResources(), L"Release(gpu) must free 100% of Stage 4 GPU resources");
				Assert::AreEqual(uint64_t(0), conn.AllocatedGpuBytes());
			}
			wc.AssertCleanLog("GpuStage4OffOriginalShadowAndLiveOnPicturePassNegativeAndPositiveControls");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuStage4CroppedLetterboxAndRebasedFaceMaskAlignsWithoutBottomQuarterShutoff)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuStage4CroppedLetterboxAndRebasedFaceMaskAlignsWithoutBottomQuarterShutoff)
		{
			// PROD-04 GPU Proof: 128x96 full source plane letterboxed to 128x64 active crop (y=[16, 80)),
			// with a face strictly in the upper active band y=[16, 48) and degraded texture in the lower active band y=[48, 80).
			// Both at native 128x96 and 2x-rebased 64x48 (crop y=[8, 40)), TD MUST protect the face band while actively repairing the bottom active band!
			WarpContext wc;
			wc.AssertReady();
			const int fullW = 128, fullH = 96;
			pl_fmt fmtY = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_BLITTABLE));
			pl_fmt fmtUv = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 2, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE | PL_FMT_CAP_BLITTABLE));
			Assert::IsTrue(fmtY != nullptr && fmtUv != nullptr);

			struct FaceDemand final : public Vpv::Skeleton::IExternalDemand
			{
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				bool FaceMaskWantedOf(const void*) const override { return true; }
			} faceDemand;

			struct CropFaceProducts final : public ITdSharedProducts
			{
				std::vector<uint8_t> faceBytes;
				bool ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal) override
				{
					causal = false;
					std::memset(&rec, 0, sizeof(rec));
					rec.unit = QualityPattern::kUnitVersion;
					rec.validityBits = QualityPattern::kValidRole | QualityPattern::kValidScore | QualityPattern::kValidRank;
					rec.seq = seq;
					rec.role = static_cast<uint8_t>((seq == 1u) ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference);
					rec.peakValley = static_cast<uint8_t>((seq == 1u) ? QualityPattern::PeakValley::Peak : QualityPattern::PeakValley::Valley);
					rec.score = (seq == 1u) ? 0.95f : 0.35f;
					rec.SetBitDepthForensics((seq == 1u) ? 2.0f : 28.0f, 0u);
					return true;
				}
				bool ReadP16(uint64_t, VpUnit::CodingEvidence::SummaryEntry&) override { return false; }
				bool ReadFocus(uint64_t, std::vector<uint8_t>&) override { return false; }
				bool ReadFace(uint64_t, std::vector<uint8_t>& bytes) override { bytes = faceBytes; return true; }
				bool ReadFaceRaster(uint64_t, int& rw, int& rh) override { rw = 128; rh = 96; return true; }
			} faceProds;

			{
				FaceMask::Grid fg{ fullW, fullH };
				FaceMask::Box faceBox{};
				faceBox.x0 = 32.0f; faceBox.y0 = 16.0f; faceBox.x1 = 96.0f; faceBox.y1 = 48.0f; faceBox.score = 0.99f;
				FaceMask::Pack(fg, { faceBox }, 0u, faceProds.faceBytes);
				Assert::IsTrue(faceProds.faceBytes.size() == fg.PayloadBytes());
			}

			struct ZeroVecEngine final : public VpMotion::IVectorEngine
			{
				pl_tex bwdTex = nullptr;
				int gw = 0, gh = 0;
				uint64_t LatestVerifiedFieldSeq() const override { return 2u; }
				uint64_t FieldEra() const override { return 1u; }
				bool FieldOf(uint64_t seq, VpMotion::VerifiedField& out) const override
				{
					if (seq < 2u || !bwdTex) return false;
					out = VpMotion::VerifiedField{};
					out.seq = seq; out.pairFrom = seq - 1u; out.pairTo = seq;
					out.bwd = bwdTex; out.gridW = gw; out.gridH = gh; out.blockSize = 16; out.scaleToSourcePx = 1.0f;
					return true;
				}
				float FieldScale() const override { return 1.0f; }
				bool GlobalFromEngine() const override { return false; }
				bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
				bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
				bool FlowIsCpuResident() const override { return false; }
				bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
				void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
			};

			std::vector<float> zeroMvBuf(static_cast<size_t>((fullW / 16) * (fullH / 16) * 4), 0.0f);
			for (int i = 0; i < (fullW / 16) * (fullH / 16); ++i)
				zeroMvBuf[static_cast<size_t>(i * 4 + 2)] = 0.98f;
			OwnedTex tZeroMv(wc.gpu);
			tZeroMv.tex = CreateFloatTex(wc.gpu, fullW / 16, fullH / 16, 4, true, false, zeroMvBuf.data());
			ZeroVecEngine zVec;
			zVec.bwdTex = tZeroMv.tex;
			zVec.gw = fullW / 16;
			zVec.gh = fullH / 16;

			for (int passScale = 1; passScale <= 2; ++passScale)
			{
				const int stW = fullW / passScale;
				const int stH = fullH / passScale;
				const int cW = stW / 2, cH = stH / 2;
				std::vector<uint16_t> yPeak(static_cast<size_t>(stW * stH), 0u);
				std::vector<uint16_t> yVal(static_cast<size_t>(stW * stH), 0u);
				std::vector<uint16_t> uvNeutral(static_cast<size_t>(cW * cH * 2), 32768u);
				auto evalCropTex = [&](double px, double py) -> double
				{
					return 450.0 + 32.0 * std::sin(2.0 * kPi * px / 12.0) * std::cos(2.0 * kPi * py / 12.0);
				};
				for (int y = 0; y < stH; ++y)
				{
					for (int x = 0; x < stW; ++x)
					{
						const double c = evalCropTex(static_cast<double>(x), static_cast<double>(y));
						double blurSum = 0.0;
						for (int dy = -3; dy <= 3; ++dy)
							for (int dx = -3; dx <= 3; ++dx)
								blurSum += evalCropTex(static_cast<double>(x + dx), static_cast<double>(y + dy));
						yPeak[static_cast<size_t>(y * stW + x)] = static_cast<uint16_t>(std::lround(c * 64.0));
						yVal[static_cast<size_t>(y * stW + x)] = static_cast<uint16_t>(std::lround((blurSum / 49.0) * 64.0));
					}
				}

				OwnedTex tP1(wc.gpu), tP2(wc.gpu), tUv(wc.gpu), tRead(wc.gpu);
				pl_tex_params tp{};
				tp.w = stW; tp.h = stH; tp.format = fmtY;
				tp.sampleable = true; tp.storable = true; tp.host_readable = true; tp.blit_dst = true;
				tp.initial_data = yPeak.data(); tP1.tex = pl_tex_create(wc.gpu, &tp);
				tp.initial_data = yVal.data(); tP2.tex = pl_tex_create(wc.gpu, &tp);
				tp.initial_data = nullptr; tRead.tex = pl_tex_create(wc.gpu, &tp);
				pl_tex_params tpc{};
				tpc.w = cW; tpc.h = cH; tpc.format = fmtUv;
				tpc.sampleable = true; tpc.storable = true; tpc.initial_data = uvNeutral.data();
				tUv.tex = pl_tex_create(wc.gpu, &tpc);

				pl_frame fr1{}, fr2{};
				fr1.num_planes = 2;
				fr1.planes[0].texture = tP1.tex; fr1.planes[0].components = 1; fr1.planes[0].component_mapping[0] = 0;
				fr1.planes[1].texture = tUv.tex; fr1.planes[1].components = 2; fr1.planes[1].component_mapping[0] = 1; fr1.planes[1].component_mapping[1] = 2;
				fr1.repr.sys = PL_COLOR_SYSTEM_BT_709; fr1.repr.levels = PL_COLOR_LEVELS_LIMITED;
				fr1.repr.bits.sample_depth = 16; fr1.repr.bits.color_depth = 10; fr1.repr.bits.bit_shift = 6;
				fr1.color.primaries = PL_COLOR_PRIM_BT_709;
				fr1.crop = { 0.0f, static_cast<float>(16 / passScale), static_cast<float>(stW), static_cast<float>(80 / passScale) };
				fr2 = fr1;
				fr2.planes[0].texture = tP2.tex;

				struct Guard { pl_gpu g; TdHostConnection c; ~Guard() { c.Release(g); } } g{ wc.gpu, {} };
				VpvRenderer::Fields s;
				s.temporalDetail = "on";
				const int hostKey = 77 + passScale;

				for (uint64_t seq = 1u; seq <= 2u; ++seq)
				{
					TdHostConnection::Frame f;
					f.settings = &s; f.host = &hostKey; f.seq = seq;
					f.width = fullW; f.height = 64; f.sourceWidth = fullW; f.sourceHeight = fullH;
					f.cropOriginX = 0.0f; f.cropOriginY = 16.0f;
					f.rebaseScaled = (passScale > 1);
					f.demand = &faceDemand; f.products = &faceProds;
					g.c.OnFrame(f);
					Assert::IsFalse(g.c.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch));
					g.c.ArmRenderContext(wc.gpu, wc.dispatch, (seq == 1u) ? fr1 : fr2, &zVec, 24.0, false, nullptr);
					pl_frame outF{};
					const double fac = 1.0 / static_cast<double>(passScale);
					Assert::IsTrue(g.c.ApplyEntrancePicturePass(
						wc.gpu, wc.dispatch, (seq == 1u) ? fr1 : fr2, outF, seq, fac, fac, 0, false, false, nullptr));
					if (seq == 2u)
					{
						pl_tex_blit_params bp{};
						bp.src = outF.planes[0].texture; bp.dst = tRead.tex;
						bp.src_rc = { 0, 0, 0, stW, stH, 1 }; bp.dst_rc = { 0, 0, 0, stW, stH, 1 };
						pl_tex_blit(wc.gpu, &bp);
						std::vector<uint16_t> yOut(static_cast<size_t>(stW * stH), 0u);
						pl_tex_transfer_params dl{}; dl.tex = tRead.tex; dl.ptr = yOut.data();
						Assert::IsTrue(pl_tex_download(wc.gpu, &dl));

						double faceDeltaSq = 0.0, botDeltaSq = 0.0;
						int faceCnt = 0, botCnt = 0;
						for (int y = 20 / passScale; y < 44 / passScale; ++y)
						{
							for (int x = 36 / passScale; x < 92 / passScale; ++x)
							{
								const double d = (static_cast<double>(yOut[static_cast<size_t>(y * stW + x)]) -
								                  static_cast<double>(yVal[static_cast<size_t>(y * stW + x)])) / 64.0;
								faceDeltaSq += d * d; ++faceCnt;
							}
						}
						for (int y = 52 / passScale; y < 76 / passScale; ++y)
						{
							for (int x = 36 / passScale; x < 92 / passScale; ++x)
							{
								const double d = (static_cast<double>(yOut[static_cast<size_t>(y * stW + x)]) -
								                  static_cast<double>(yVal[static_cast<size_t>(y * stW + x)])) / 64.0;
								botDeltaSq += d * d; ++botCnt;
							}
						}
						Assert::IsTrue(std::sqrt(faceDeltaSq / faceCnt) <= 1e-3,
							L"Face-protected upper active band must remain untouched");
						const double botRms = std::sqrt(botDeltaSq / botCnt);
						Assert::IsTrue(botRms > 1.5,
							FmtMsg("Bottom active-picture quarter must actively receive temporal detail repair (never shut off!) passScale=%d botRms=%.3f", passScale, botRms).c_str());
					}
				}
			}
			wc.AssertCleanLog("GpuStage4CroppedLetterboxAndRebasedFaceMaskAlignsWithoutBottomQuarterShutoff");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuStage4SpareHostFullH0PrecomputesAheadWithoutEvictingPrevOrNextPeak)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuStage4SpareHostFullH0PrecomputesAheadWithoutEvictingPrevOrNextPeak)
		{
			// PROD-13 GPU Proof: 6-slot codeRing + bandRing_ under FullH0 (E=4) with SpareHost post-present execution
			// precomputes 4 ahead frames {t+1..t+4} while keeping {t-1, t, t+1} warm (liveFarthestMissing == false, FullH0 preserved!).
			WarpContext wc;
			wc.AssertReady();
			const int w = 64, h = 48, cw = 32, ch = 24;
			pl_fmt fmtY = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 1, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			pl_fmt fmtUv = pl_find_fmt(wc.gpu, PL_FMT_UNORM, 2, 16, 16,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE));
			Assert::IsTrue(fmtY != nullptr && fmtUv != nullptr);

			std::vector<uint16_t> uvInit(static_cast<size_t>(cw * ch * 2), 32768u);
			OwnedTex tUv(wc.gpu);
			{
				pl_tex_params tpc{};
				tpc.w = cw; tpc.h = ch; tpc.format = fmtUv;
				tpc.sampleable = true; tpc.storable = true; tpc.initial_data = uvInit.data();
				tUv.tex = pl_tex_create(wc.gpu, &tpc);
			}

			std::vector<std::unique_ptr<OwnedTex>> yTexPool;
			std::map<uint64_t, pl_tex> seqTex;
			for (uint64_t s = 1u; s <= 8u; ++s)
			{
				std::vector<uint16_t> yData(static_cast<size_t>(w * h), 0u);
				for (int i = 0; i < w * h; ++i)
					yData[static_cast<size_t>(i)] = static_cast<uint16_t>((300 + (i + s * 17) % 400) * 64);
				std::unique_ptr<OwnedTex> ot(new OwnedTex(wc.gpu));
				pl_tex_params tp{};
				tp.w = w; tp.h = h; tp.format = fmtY;
				tp.sampleable = true; tp.storable = true; tp.initial_data = yData.data();
				ot->tex = pl_tex_create(wc.gpu, &tp);
				Assert::IsNotNull(ot->tex);
				seqTex[s] = ot->tex;
				yTexPool.push_back(std::move(ot));
			}

			struct SpareDemand final : public Vpv::Skeleton::IExternalDemand
			{
				VpSkeleton::SpareHost spare;
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo = std::make_shared<VpSkeleton::SkeletonMemo>();
				double declaredSliceMs = 0.0;
				uint64_t maxQueuedSeq = 8u;
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				VpSkeleton::SpareHost* SpareHostOf(const void*) override { return &spare; }
				void SetTdDeclaredSliceMs(const void*, double ms, uint8_t) override { declaredSliceMs = ms; }
				bool SlotBudgetSnapshotOf(const void*, double& periodMs, double& renderMs, double& budgetMs, bool& measured) const override
				{
					periodMs = 16.67; renderMs = 6.0; budgetMs = 8.0; measured = true;
					return true;
				}
				Vpv::Skeleton::FrameMemo MemoFor(const void* host, uint64_t seq) override
				{
					if (seq == 0u || seq > maxQueuedSeq)
						return Vpv::Skeleton::FrameMemo{};
					Vpv::Skeleton::FrameMemo fm;
					fm.memo = memo;
					fm.host = host;
					fm.seq = seq;
					return fm;
				}
			} demand;

			demand.memo->SetRenderThread(std::this_thread::get_id());
			VpSkeleton::OwnerFill p13Fill;
			p13Fill.view = true;
			p13Fill.frameScoped = true;
			p13Fill.variantAxes = VpSkeleton::VariantKey::kAxisPlane;
			p13Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool
			{
				auto it = seqTex.find(req.seq);
				if (it == seqTex.end())
					return false;
				out.gpu.resource = const_cast<pl_tex_t*>(it->second);
				out.gpu.width = static_cast<uint32_t>(w);
				out.gpu.height = static_cast<uint32_t>(h);
				out.gpu.bytes = 0u;
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Frame;
				return true;
			};
			Assert::IsTrue(demand.memo->RegisterOwnerFill(
				VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP13SourceRing), p13Fill) ==
				VpSkeleton::SkeletonMemo::Registration::Registered);

			struct Guard { pl_gpu g; TdHostConnection c; ~Guard() { c.Release(g); } } g{ wc.gpu, {} };
			VpvRenderer::Fields s;
			s.temporalDetail = "on";
			const int hostKey = 91;

			auto makeFrame = [&](uint64_t seq) -> pl_frame
			{
				pl_frame fr{};
				fr.num_planes = 2;
				fr.planes[0].texture = seqTex[seq]; fr.planes[0].components = 1; fr.planes[0].component_mapping[0] = 0;
				fr.planes[1].texture = tUv.tex; fr.planes[1].components = 2; fr.planes[1].component_mapping[0] = 1; fr.planes[1].component_mapping[1] = 2;
				fr.repr.sys = PL_COLOR_SYSTEM_BT_709; fr.repr.levels = PL_COLOR_LEVELS_LIMITED;
				fr.repr.bits.sample_depth = 16; fr.repr.bits.color_depth = 10; fr.repr.bits.bit_shift = 6;
				fr.color.primaries = PL_COLOR_PRIM_BT_709;
				fr.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
				return fr;
			};

			// Walk frames 1..3 with SpareHost firing after each frame (FullH0 E=4 -> precomputes 4 ahead frames in 6-slot ring!).
			for (uint64_t seq = 1u; seq <= 3u; ++seq)
			{
				TdHostConnection::Frame f;
				f.settings = &s; f.host = &hostKey; f.seq = seq; f.width = w; f.height = h;
				f.lookaheadFrames = 4;
				f.demand = &demand;
				g.c.OnFrame(f);
				Assert::IsTrue(g.c.LastHorizonDecision().level == HorizonLevel::FullH0,
					L"6-slot codeRing/bandRing_ must keep nextPeak warm and preserve FullH0 without stepping down to H1");

				pl_frame curFr = makeFrame(seq);
				g.c.ArmRenderContext(wc.gpu, wc.dispatch, curFr, nullptr, 24.0, false, nullptr);
				pl_frame outFr{};
				Assert::IsTrue(g.c.ApplyEntrancePicturePass(
					wc.gpu, wc.dispatch, curFr, outFr, seq, 1.0, 1.0, 0, false, false, nullptr));

				demand.spare.NotePresented(seq, false);
				demand.spare.SetBudget(8.0, demand.declaredSliceMs > 0.0 ? demand.declaredSliceMs : 4.0);
				const VpSkeleton::SpareReport rep = demand.spare.Fire(VpSkeleton::SpareTrigger::PostPresentNoExtras);
				Assert::IsTrue(rep.outcome == VpSkeleton::SpareOutcome::Ran);
			}
			Assert::IsTrue(g.c.SparePrecomputeRuns() >= 4u,
				L"SpareHost must precompute ahead P13 bandRing_ frames");
			wc.AssertCleanLog("GpuStage4SpareHostFullH0PrecomputesAheadWithoutEvictingPrevOrNextPeak");
		}
	};
}
}
