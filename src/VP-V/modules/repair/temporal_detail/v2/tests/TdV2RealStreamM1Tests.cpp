// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Real-Stream Milestone 1 (M1A + M1B) Synthetic Physics & GPU WARP Parity Tests:
//   1. RigidTrackedObjectRecoversDetailWithoutSilhouetteGhosting (M1A + ungated silhouette & corrupt-MV negative controls)
//   2. AsymmetricPeakBeatsBlurryNoisyNeighbor (M1B in BOTH C_12 >= 0 and C_12 < 0 regimes + legacy symmetric negative control)
//   3. DpbHeldOutAcceptsLawfulQuantMeanShiftRejectsSceneDrift (M1B-4 H_L(0)=1.0 vs pre-fix gains.low negative control)
//   4. DefaultOffSwitchesPreserveLegacyBehaviorAndWarpGpuParity (default-OFF invariants + real D3D11 WARP compile & CPU==GPU parity
//      across Luma + Chroma, Reference + RealTime, Chroma AnchorVeto, and standalone kPassAnchorHeldOutCheck)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Shaders.h>
#include <VP-V/modules/repair/temporal_detail/v2/tests/TdV2ChromaFp32ParityBound.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2M1SynthNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;

	template<typename... Args>
	static std::wstring WMsg(const char* fmt, Args... args)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, args...);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double MseToPsnrGainDb(double mseIn, double mseOut)
	{
		if (!(mseIn > 1e-12) || !(mseOut > 1e-12))
			return (mseIn > 1e-12 && mseOut <= 1e-12) ? 60.0 : 0.0;
		return 10.0 * std::log10(mseIn / mseOut);
	}

	static double MultiFreqTexture(double x, double y)
	{
		return 42.0 * std::sin(2.0 * kPi * (x * 0.17 + y * 0.09))
		     + 34.0 * std::cos(2.0 * kPi * (x * 0.31 - y * 0.23))
		     + 26.0 * std::sin(2.0 * kPi * (x * 0.43 + y * 0.37))
		     + 18.0 * std::cos(2.0 * kPi * (x * 0.07 + y * 0.13));
	}

	static double DeadZoneQuantize(double val, double base, double delta, double phi = kDeadZonePhiInter)
	{
		const double d = val - base;
		const double theta = (1.0 - phi) * delta;
		const double ad = std::fabs(d);
		if (ad < theta)
			return base;
		const double level = std::floor(ad / delta + phi);
		const double rec = level * delta;
		return base + (d >= 0.0 ? rec : -rec);
	}

	static TdV2Plane GaussianBlur(const TdV2Plane& src, double sigma)
	{
		const auto taps = VpUnit::BandFromBase::Taps<double>(sigma, 3.0, true, 0.0);
		const int rad = static_cast<int>(taps.size() / 2);
		TdV2Plane tmp(src.w, src.h, 0.0);
		TdV2Plane out(src.w, src.h, 0.0);
		for (int y = 0; y < src.h; ++y)
		{
			for (int x = 0; x < src.w; ++x)
			{
				double acc = 0.0;
				for (int k = -rad; k <= rad; ++k)
				{
					const int sx = (std::max)(0, (std::min)(src.w - 1, x + k));
					acc += taps[static_cast<size_t>(k + rad)] * src.at(sx, y);
				}
				tmp.at(x, y) = acc;
			}
		}
		for (int y = 0; y < src.h; ++y)
		{
			for (int x = 0; x < src.w; ++x)
			{
				double acc = 0.0;
				for (int k = -rad; k <= rad; ++k)
				{
					const int sy = (std::max)(0, (std::min)(src.h - 1, y + k));
					acc += taps[static_cast<size_t>(k + rad)] * tmp.at(x, sy);
				}
				out.at(x, y) = acc;
			}
		}
		return out;
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		Assert::AreEqual(a.v.size(), b.v.size(), L"MaxAbsDiff plane size mismatch");
		double mx = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			mx = (std::max)(mx, std::fabs(a.v[i] - b.v[i]));
		return mx;
	}

	struct ScopedPlTex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		ScopedPlTex() = default;
		ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~ScopedPlTex() { Reset(); }
		ScopedPlTex(const ScopedPlTex&) = delete;
		ScopedPlTex& operator=(const ScopedPlTex&) = delete;
		ScopedPlTex(ScopedPlTex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.gpu = nullptr; o.tex = nullptr; }
		ScopedPlTex& operator=(ScopedPlTex&& o) noexcept
		{
			if (this != &o) { Reset(); gpu = o.gpu; tex = o.tex; o.gpu = nullptr; o.tex = nullptr; }
			return *this;
		}
		void Reset()
		{
			if (gpu && tex) pl_tex_destroy(gpu, &tex);
			tex = nullptr;
		}
		operator pl_tex() const { return tex; }
	};

	template<typename Eng>
	struct ScopedEngineRelease
	{
		pl_gpu gpu = nullptr;
		Eng* eng = nullptr;
		ScopedEngineRelease(pl_gpu g, Eng& e) : gpu(g), eng(&e) {}
		~ScopedEngineRelease() { if (gpu && eng) eng->Release(gpu); }
		ScopedEngineRelease(const ScopedEngineRelease&) = delete;
		ScopedEngineRelease& operator=(const ScopedEngineRelease&) = delete;
	};

	struct WarpContext
	{
		std::string capturedLog;
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
		{
			auto* out = static_cast<std::string*>(priv);
			if (out == nullptr || msg == nullptr || level > PL_LOG_WARN)
				return;
			const std::string line(msg);
			if (line.find("Spent ") != std::string::npos &&
			    line.find(" ms ") != std::string::npos &&
			    line.find("(slow!)") != std::string::npos)
			{
				return;
			}
			if (!out->empty())
				*out += '\n';
			*out += line;
		}

		WarpContext()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &WarpContext::OnPlLog;
			lp.log_priv = &capturedLog;
			log = pl_log_create(PL_API_VER, &lp);
			if (!log) return;
			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			if (!d3d11) return;
			gpu = d3d11->gpu;
			if (!gpu) return;
			dispatch = pl_dispatch_create(log, gpu);
		}

		void AssertReady() const
		{
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			Assert::IsNotNull(gpu, L"pl_d3d11->gpu null");
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
		}

		void AssertCleanLog() const
		{
			Assert::IsTrue(capturedLog.empty(),
				WMsg("Unexpected libplacebo warning/error log: %s", capturedLog.c_str()).c_str());
		}

		~WarpContext()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (log) pl_log_destroy(&log);
		}
	};
} // namespace TdV2M1SynthNs

TEST_CLASS(TdV2RealStreamM1Tests)
{
public:
	// =========================================================================
	// 1. M1A: RigidTrackedObjectRecoversDetailWithoutSilhouetteGhosting
	// =========================================================================
	TEST_METHOD(RigidTrackedObjectRecoversDetailWithoutSilhouetteGhosting)
	{
		using namespace TdV2M1SynthNs;
		const int W = 256, H = 256, cellPx = kCanonicalBlockPx;
		const int cw = W / cellPx, ch = H / cellPx;
		const double cxCur = 128.0, cyCur = 128.0, R = 48.0;
		const int frameSpan = 4;
		const double shiftX = 12.0; // 3.0 px/frame over 4-frame span

		auto renderFrame = [&](double discCx, bool quantizeDisc, double delta) -> TdV2Plane
		{
			TdV2Plane p(W, H, 0.0);
			for (int y = 0; y < H; ++y)
			{
				for (int x = 0; x < W; ++x)
				{
					const double dx = static_cast<double>(x) - discCx;
					const double dy = static_cast<double>(y) - cyCur;
					if (std::hypot(dx, dy) <= R)
					{
						const double clean = 620.0 + MultiFreqTexture(dx, dy);
						p.at(x, y) = quantizeDisc ? DeadZoneQuantize(clean, 620.0, delta) : clean;
					}
					else
					{
						p.at(x, y) = 300.0 + 18.0 * std::sin(2.0 * kPi * (x * 0.06 + y * 0.05));
					}
				}
			}
			return p;
		};

		const TdV2Plane gtCur = renderFrame(cxCur, false, 1.0);
		const TdV2Plane valCur = renderFrame(cxCur, true, 12.0);
		const TdV2Plane prevClean = renderFrame(cxCur - shiftX, false, 1.0);
		const TdV2Plane nextClean = renderFrame(cxCur + shiftX, false, 1.0);

		std::vector<uint8_t> cellInDisc(static_cast<size_t>(cw * ch), 0u);
		std::vector<uint8_t> cellIsRim(static_cast<size_t>(cw * ch), 0u);
		std::vector<uint8_t> cellIsInterior(static_cast<size_t>(cw * ch), 0u);
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t ci = static_cast<size_t>(cy) * cw + cx;
				bool hasIn = false, hasOut = false;
				for (int y = cy * cellPx; y < (cy + 1) * cellPx; ++y)
					for (int x = cx * cellPx; x < (cx + 1) * cellPx; ++x)
					{
						if (std::hypot(x - cxCur, y - cyCur) <= R) hasIn = true;
						else hasOut = true;
					}
				if (hasIn && hasOut) cellIsRim[ci] = 1u;
				else if (hasIn) cellInDisc[ci] = 1u;
			}
		}
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t ci = static_cast<size_t>(cy) * cw + cx;
				if (!cellInDisc[ci]) continue;
				bool touchesRim = false;
				const int dxs[4] = { -1, 1, 0, 0 };
				const int dys[4] = { 0, 0, -1, 1 };
				for (int n = 0; n < 4; ++n)
				{
					const int nx = cx + dxs[n], ny = cy + dys[n];
					if (nx < 0 || nx >= cw || ny < 0 || ny >= ch || !cellInDisc[static_cast<size_t>(ny) * cw + nx])
						touchesRim = true;
				}
				if (!touchesRim)
					cellIsInterior[ci] = 1u;
			}
		}

		auto buildMotion = [&](double vxObj, int corruptCellIdx = -1) -> CellMotionField
		{
			CellMotionField mf;
			mf.cellsW = cw;
			mf.cellsH = ch;
			const size_t n = static_cast<size_t>(cw * ch);
			mf.vx.assign(n, 0.0);
			mf.vy.assign(n, 0.0);
			mf.camVx.assign(n, 0.0);
			mf.camVy.assign(n, 0.0);
			mf.cls.assign(n, RegionMotionClass::Camera);
			mf.valid.assign(n, 1u);
			mf.confidence.assign(n, 1.0);
			mf.fbErrorPx.assign(n, 0.05);
			for (size_t ci = 0; ci < n; ++ci)
			{
				if (cellInDisc[ci])
				{
					mf.cls[ci] = RegionMotionClass::Object;
					mf.vx[ci] = vxObj;
				}
				if (cellIsRim[ci])
				{
					mf.cls[ci] = RegionMotionClass::Object;
					mf.vx[ci] = vxObj * 0.5;
					mf.fbErrorPx[ci] = 1.5;
				}
			}
			if (corruptCellIdx >= 0 && static_cast<size_t>(corruptCellIdx) < n)
			{
				mf.vx[static_cast<size_t>(corruptCellIdx)] += 6.0;
				mf.fbErrorPx[static_cast<size_t>(corruptCellIdx)] = 1.5;
			}
			return mf;
		};

		const CellMotionField mfPrev = buildMotion(-shiftX);
		const CellMotionField mfNext = buildMotion(+shiftX);

		auto runCase = [&](bool enableM1A, const CellMotionField& pMf, const CellMotionField& nMf) -> FrameProcessResult
		{
			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableSmoothWarpVectors = false;
			cfg.enableTrajectoryMotionDilation = true;
			cfg.enablePerCornerHuber = true;
			cfg.enableEvidenceMotionGate = enableM1A;
			TdV2ReferenceEngine eng(cfg);
			FrameProcessInput in;
			in.seq = 1;
			in.receivedY = valCur;
			in.hasCleanSplit = true;
			in.cleanY = valCur;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 12.0;
			in.deadZonePhi = kDeadZonePhiInter;
			in.zeroCoeffFraction = 0.5;
			in.prevPeak.cleanPlane = &prevClean;
			in.prevPeak.motion = &pMf;
			in.prevPeak.frameSpan = frameSpan;
			in.nextPeak.cleanPlane = &nextClean;
			in.nextPeak.motion = &nMf;
			in.nextPeak.frameSpan = frameSpan;
			StandInRegistry si;
			return eng.ProcessFrame(in, &si);
		};

		const FrameProcessResult resLegacy = runCase(false, mfPrev, mfNext);
		const FrameProcessResult resM1A = runCase(true, mfPrev, mfNext);

		// Mandatory ungated negative control on exact same warped references & rim vectors:
		TdV2Plane ungatedPlane = valCur;
		for (int cy = 0; cy < ch; ++cy)
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t ci = static_cast<size_t>(cy) * cw + cx;
				for (int y = cy * cellPx; y < (cy + 1) * cellPx; ++y)
					for (int x = cx * cellPx; x < (cx + 1) * cellPx; ++x)
					{
						const int spx = (std::max)(0, (std::min)(W - 1, static_cast<int>(std::lround(x + mfPrev.vx[ci]))));
						const int snx = (std::max)(0, (std::min)(W - 1, static_cast<int>(std::lround(x + mfNext.vx[ci]))));
						ungatedPlane.at(x, y) = 0.5 * (prevClean.at(spx, y) + nextClean.at(snx, y));
					}
			}

		auto measureMse = [&](const TdV2Plane& cand, const std::vector<uint8_t>& mask) -> double
		{
			double sum = 0.0;
			size_t cnt = 0;
			for (int cy = 0; cy < ch; ++cy)
				for (int cx = 0; cx < cw; ++cx)
				{
					if (!mask[static_cast<size_t>(cy) * cw + cx]) continue;
					for (int y = cy * cellPx; y < (cy + 1) * cellPx; ++y)
						for (int x = cx * cellPx; x < (cx + 1) * cellPx; ++x)
						{
							const double e = cand.at(x, y) - gtCur.at(x, y);
							sum += e * e;
							++cnt;
						}
				}
			return cnt > 0 ? (sum / static_cast<double>(cnt)) : 0.0;
		};

		const double mseIntIn = measureMse(valCur, cellIsInterior);
		const double gainLegacyDb = MseToPsnrGainDb(mseIntIn, measureMse(resLegacy.outputY, cellIsInterior));
		const double gainM1ADb = MseToPsnrGainDb(mseIntIn, measureMse(resM1A.outputY, cellIsInterior));
		Assert::IsTrue(std::fabs(gainLegacyDb) < 0.05, WMsg("Legacy motion gate expected ~0.0 dB, got %.3f", gainLegacyDb).c_str());
		Assert::IsTrue(gainM1ADb >= 1.5, WMsg("M1A interior expected >= +1.5 dB, got %.3f", gainM1ADb).c_str());

		double maxRimW = 0.0;
		for (size_t ci = 0; ci < cellIsRim.size(); ++ci)
			if (cellIsRim[ci])
				for (int b = 0; b < 3; ++b)
					for (int k = 0; k < 2; ++k)
						maxRimW = (std::max)(maxRimW, resM1A.lumaCellWeights[b][k][ci]);
		Assert::IsTrue(maxRimW <= 1e-6, WMsg("M1A silhouette rim must close to w==0, got %.6f", maxRimW).c_str());

		const double mseRimIn = measureMse(valCur, cellIsRim);
		const double mseRimUngated = measureMse(ungatedPlane, cellIsRim);
		const double ungatedRisePct = 100.0 * (mseRimUngated - mseRimIn) / mseRimIn;
		Assert::IsTrue(ungatedRisePct > 100.0, WMsg("Ungated negative control must exceed +100%% rim MSE rise, got %.1f%%", ungatedRisePct).c_str());

		int corruptCell = -1;
		for (size_t ci = 0; ci < cellIsInterior.size(); ++ci)
			if (cellIsInterior[ci]) { corruptCell = static_cast<int>(ci); break; }
		Assert::IsTrue(corruptCell >= 0);
		const CellMotionField mfPrevCor = buildMotion(-shiftX, corruptCell);
		const CellMotionField mfNextCor = buildMotion(+shiftX, corruptCell);
		const FrameProcessResult resCor = runCase(true, mfPrevCor, mfNextCor);
		double maxCorW = 0.0;
		for (int b = 0; b < 3; ++b)
			for (int k = 0; k < 2; ++k)
				maxCorW = (std::max)(maxCorW, resCor.lumaCellWeights[b][k][static_cast<size_t>(corruptCell)]);
		Assert::IsTrue(maxCorW <= 1e-6, WMsg("Corrupted-vector interior cell must close to w==0, got %.6f", maxCorW).c_str());
	}

	// =========================================================================
	// 2. M1B: AsymmetricPeakBeatsBlurryNoisyNeighbor (BOTH C_12 >= 0 & C_12 < 0)
	// =========================================================================
	TEST_METHOD(AsymmetricPeakBeatsBlurryNoisyNeighbor)
	{
		using namespace TdV2M1SynthNs;
		const int W = 128, H = 128, cellPx = kCanonicalBlockPx;
		const int cw = W / cellPx, ch = H / cellPx;

		TdV2Plane gt(W, H, 0.0), prevClean(W, H, 0.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
			{
				gt.at(x, y) = 512.0 + MultiFreqTexture(x, y);
				prevClean.at(x, y) = DeadZoneQuantize(gt.at(x, y), 512.0, 4.0);
			}

		const TdV2Plane nextBlurred = GaussianBlur(gt, 2.0);
		TdV2Plane nextClean(W, H, 0.0);
		std::mt19937 rngNext(20261207u);
		std::uniform_real_distribution<double> uNext(-12.0, 12.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
				nextClean.at(x, y) = nextBlurred.at(x, y) + uNext(rngNext);

		TdV2Plane valBiPred(W, H, 0.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
				valBiPred.at(x, y) = DeadZoneQuantize(0.55 * gt.at(x, y) + 0.45 * nextBlurred.at(x, y), 512.0, 16.0);

		// Regime A (C_12 >= 0, betaBiPred == 0 in BOTH M and H): attenuated dead-zone valley (alpha = 0.55, Delta = 6)
		// sitting between a sharp low-QP peak (gamma_prev = 1.0, Delta = 4) and a soft/noisy high-QP neighbor
		// (gamma_next = 0.60 + Delta = 36 uniform noise) so C_12 = +(1 - alpha)*(gamma_next - alpha)*S > 0 everywhere!
		TdV2Plane gtRegA(W, H, 0.0), prevRegA(W, H, 0.0), valPosC12(W, H, 0.0), nextRegA(W, H, 0.0);
		std::mt19937 rngNextA(20261209u);
		std::uniform_real_distribution<double> uNextA(-18.0, 18.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
			{
				const double s = 512.0
					+ 32.0 * std::sin(2.0 * kPi * (x * 0.08 + y * 0.05))
					+ 28.0 * std::cos(2.0 * kPi * (x * 0.11 - y * 0.07))
					+ 32.0 * std::sin(2.0 * kPi * (x * 0.27 + y * 0.21))
					+ 28.0 * std::cos(2.0 * kPi * (x * 0.35 - y * 0.29));
				gtRegA.at(x, y) = s;
				prevRegA.at(x, y) = DeadZoneQuantize(s, 512.0, 4.0);
				valPosC12.at(x, y) = DeadZoneQuantize(512.0 + 0.55 * (s - 512.0), 512.0, 6.0);
				nextRegA.at(x, y) = 512.0 + 0.60 * (s - 512.0) + uNextA(rngNextA);
			}

		const CellMotionField mfZero = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		auto verifyRegime = [&](const char* label, const TdV2Plane& gtUse, const TdV2Plane& prevUse, const TdV2Plane& nextUse, const TdV2Plane& valPlane, bool expectNegC12)
		{
			const ActiveRect ar = ActiveRect::Full(W, H);
			const ThreeBandPlanes curB = DecomposeActiveBands(valPlane, ar);
			const ThreeBandPlanes prevB = DecomposeActiveBands(prevUse, ar);
			const ThreeBandPlanes nextB = DecomposeActiveBands(nextUse, ar);
			double c12M = 0.0;
			size_t nPx = 0;
			for (int y = 16; y < H - 16; ++y)
				for (int x = 16; x < W - 16; ++x)
				{
					c12M += (curB.M.at(x, y) - prevB.M.at(x, y)) * (curB.M.at(x, y) - nextB.M.at(x, y));
					++nPx;
				}
			c12M /= static_cast<double>(nPx);
			if (expectNegC12)
				Assert::IsTrue(c12M < 0.0, WMsg("%s expected C_12 < 0, got %.3f", label, c12M).c_str());
			else
				Assert::IsTrue(c12M >= 0.0, WMsg("%s expected C_12 >= 0, got %.3f", label, c12M).c_str());

			auto runOne = [&](bool enableM1B) -> FrameProcessResult
			{
				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.pixelBoundKappa = 3.0;
				cfg.enableAsymmetricBlindC = enableM1B;
				TdV2ReferenceEngine eng(cfg);
				FrameProcessInput in;
				in.seq = 1;
				in.receivedY = valPlane;
				in.hasCleanSplit = true;
				in.cleanY = valPlane;
				in.hasStepPrior = true;
				in.estimatedStepDelta = 16.0;
				in.deadZonePhi = kDeadZonePhiInter;
				in.zeroCoeffFraction = 0.5;
				in.prevPeak.cleanPlane = &prevUse;
				in.prevPeak.motion = &mfZero;
				in.nextPeak.cleanPlane = &nextUse;
				in.nextPeak.motion = &mfZero;
				StandInRegistry si;
				return eng.ProcessFrame(in, &si);
			};

			const FrameProcessResult resLegacy = runOne(false);
			const FrameProcessResult resM1B = runOne(true);

			auto evalStats = [&](const FrameProcessResult& r, double& mse, double& wPrevAvg, double& wNextMax)
			{
				double mseSum = 0.0;
				size_t pCnt = 0;
				for (int y = 16; y < H - 16; ++y)
					for (int x = 16; x < W - 16; ++x)
					{
						const double e = r.outputY.at(x, y) - gtUse.at(x, y);
						mseSum += e * e;
						++pCnt;
					}
				mse = mseSum / static_cast<double>(pCnt);
				double wPM = 0.0, wNM = 0.0, wPH = 0.0, wNH = 0.0;
				size_t cCnt = 0;
				for (int cy = 1; cy < ch - 1; ++cy)
					for (int cx = 1; cx < cw - 1; ++cx)
					{
						const size_t ci = static_cast<size_t>(cy) * cw + cx;
						wPM += r.lumaCellWeights[1][0][ci];
						wNM += r.lumaCellWeights[1][1][ci];
						wPH += r.lumaCellWeights[2][0][ci];
						wNH += r.lumaCellWeights[2][1][ci];
						++cCnt;
					}
				const double inv = 1.0 / static_cast<double>(cCnt);
				wPrevAvg = 0.5 * (wPM + wPH) * inv;
				wNextMax = (std::max)(wNM * inv, wNH * inv);
			};

			double mseIn = 0.0;
			{
				size_t pCnt = 0;
				for (int y = 16; y < H - 16; ++y)
					for (int x = 16; x < W - 16; ++x)
					{
						const double e = valPlane.at(x, y) - gtUse.at(x, y);
						mseIn += e * e;
						++pCnt;
					}
				mseIn /= static_cast<double>(pCnt);
			}
			double mseLeg = 0.0, wPLeg = 0.0, wNLeg = 0.0;
			double mseM1B = 0.0, wPM1B = 0.0, wNM1B = 0.0;
			evalStats(resLegacy, mseLeg, wPLeg, wNLeg);
			evalStats(resM1B, mseM1B, wPM1B, wNM1B);
			const double gainLegDb = MseToPsnrGainDb(mseIn, mseLeg);
			const double gainM1BDb = MseToPsnrGainDb(mseIn, mseM1B);

			Assert::IsTrue(wPM1B >= 0.65, WMsg("%s M1B wPrevAvg=%.3f < 0.65", label, wPM1B).c_str());
			Assert::IsTrue(wNM1B <= 0.05, WMsg("%s M1B wNextMax=%.3f > 0.05", label, wNM1B).c_str());
			Assert::IsTrue(gainM1BDb >= 2.0, WMsg("%s M1B gain=%.3f < 2.0 dB", label, gainM1BDb).c_str());
			Assert::IsTrue((wNLeg > 0.15) || ((gainM1BDb - gainLegDb) > 1.0),
				WMsg("%s legacy negative control must leak wNext>0.15 or lose >1.0 dB (wNLeg=%.3f, dGain=%.3f)",
					label, wNLeg, gainM1BDb - gainLegDb).c_str());
		};

		verifyRegime("RegimeA_PosC12", gtRegA, prevRegA, nextRegA, valPosC12, false);
		verifyRegime("RegimeB_NegC12", gt, prevClean, nextClean, valBiPred, true);
	}

	// =========================================================================
	// 2b. BLOCKER-1 Negative Control: Clean Peak + Uncorrelated Noisy/Ringing Ref
	// =========================================================================
	TEST_METHOD(CleanPeakPlusNoisyReferenceZeroInjection)
	{
		using namespace TdV2M1SynthNs;
		// Analytical negative control: naive (cleanRefE - cleanCurE) without subtracting ownCkk falsely yields
		// cAsym == U_k == C_kk on uncorrelated reference noise/ringing over a zero-error clean peak (both flat
		// S == 0 and textured S == 100), whereas Pythagorean 2<Y_k - X, X> = (refE - curE) - ownCkk cancels U_k == 0!
		auto naiveWithoutSubtractOwnCkk = [](double curE, double refE, double ownCkk, double qM, double nEff) -> double
		{
			const double dE = refE - curE;
			const double seM = 4.0 * std::sqrt(ownCkk * curE / nEff);
			return (dE > (std::max)(qM, seM)) ? (std::min)(ownCkk, dE) : 0.0;
		};
		const double naiveFlat = naiveWithoutSubtractOwnCkk(0.0, 50.0, 50.0, 1.0, 64.0);
		const double fixedFlat = EstimateAsymmetricParsevalDeficitC(0.0, 50.0, 50.0, 50.0, 0.0, 1.0, 64.0);
		const double naiveTex = naiveWithoutSubtractOwnCkk(100.0, 150.0, 50.0, 1.0, 64.0);
		const double fixedTex = EstimateAsymmetricParsevalDeficitC(100.0, 150.0, 50.0, 50.0, 0.0, 1.0, 64.0);
		Assert::IsTrue(naiveFlat >= 49.0 && naiveTex >= 49.0, L"Naive negative control must falsely return cAsym == C_kk");
		Assert::IsTrue(fixedFlat == 0.0 && fixedTex == 0.0, L"Pythagorean EstimateAsymmetricParsevalDeficitC must return exact 0 on clean peak + noise");

		// End-to-end clean textured peak + two orthogonal ringing/noise refs (exact C_01 == 0):
		const int W = 128, H = 128, cellPx = kCanonicalBlockPx;
		const int cw = W / cellPx, ch = H / cellPx;
		TdV2Plane cleanPeak(W, H, 0.0), noisyPrev(W, H, 0.0), noisyNext(W, H, 0.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
			{
				const double s = 512.0 + MultiFreqTexture(x, y);
				cleanPeak.at(x, y) = s;
				noisyPrev.at(x, y) = s + 12.0 * std::cos(2.0 * kPi * (x * 0.25));
				noisyNext.at(x, y) = s + 12.0 * std::cos(2.0 * kPi * (y * 0.25));
			}
		const CellMotionField mfZero = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.enableAsymmetricBlindC = true;
		cfg.pixelBoundKappa = 3.0;
		TdV2ReferenceEngine eng(cfg);
		FrameProcessInput in;
		in.seq = 1;
		in.receivedY = cleanPeak;
		in.hasCleanSplit = true;
		in.cleanY = cleanPeak;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 16.0;
		in.deadZonePhi = kDeadZonePhiInter;
		in.zeroCoeffFraction = 0.5;
		in.prevPeak.cleanPlane = &noisyPrev;
		in.prevPeak.motion = &mfZero;
		in.nextPeak.cleanPlane = &noisyNext;
		in.nextPeak.motion = &mfZero;
		StandInRegistry si;
		const FrameProcessResult res = eng.ProcessFrame(in, &si);
		double maxWNoisy = 0.0;
		for (int b = 1; b <= 2; ++b)
			for (int k = 0; k < 2; ++k)
				for (int cy = 1; cy < ch - 1; ++cy)
					for (int cx = 1; cx < cw - 1; ++cx)
						maxWNoisy = (std::max)(maxWNoisy, res.lumaCellWeights[b][k][static_cast<size_t>(cy) * cw + cx]);
		double mseInjected = 0.0;
		size_t cnt = 0;
		for (int y = 16; y < H - 16; ++y)
			for (int x = 16; x < W - 16; ++x)
			{
				const double e = res.outputY.at(x, y) - cleanPeak.at(x, y);
				mseInjected += e * e;
				++cnt;
			}
		mseInjected /= static_cast<double>(cnt);
		Assert::IsTrue(maxWNoisy <= 1e-6, WMsg("Clean peak must assign w==0 to noisy refs, got %.6f", maxWNoisy).c_str());
		Assert::IsTrue(mseInjected < 1e-3, WMsg("Clean peak must inject ~0 MSE, got %.6f", mseInjected).c_str());
	}

	// =========================================================================
	// 3. M1B-4: DpbHeldOutAcceptsLawfulQuantMeanShiftRejectsSceneDrift
	// =========================================================================
	TEST_METHOD(DpbHeldOutAcceptsLawfulQuantMeanShiftRejectsSceneDrift)
	{
		using namespace TdV2M1SynthNs;
		const int W = 128, H = 128, cellPx = kCanonicalBlockPx;
		const int cw = W / cellPx, ch = H / cellPx;

		TdV2Plane anchorFrame(W, H, 0.0), curFrame(W, H, 0.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
			{
				anchorFrame.at(x, y) = 512.0 + 30.0 * std::sin(2.0 * kPi * (x * 0.15 + y * 0.11));
				curFrame.at(x, y) = anchorFrame.at(x, y) + ((x < 64) ? 0.5 : 6.0);
			}

		const CellMotionField mfZero = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		auto runDpb = [&](bool enableM1B, size_t& leftRej, size_t& rightRej) -> FrameProcessResult
		{
			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableAnchoredCarry = true;
			cfg.pixelBoundKappa = 1.0;
			cfg.enableAsymmetricBlindC = enableM1B;
			TdV2ReferenceEngine eng(cfg);
			StandInRegistry si;

			FrameProcessInput in0;
			in0.seq = 0;
			in0.receivedY = anchorFrame;
			in0.hasCleanSplit = true;
			in0.cleanY = anchorFrame;
			in0.isConfirmedPeak = true;
			in0.hasStepPrior = true;
			in0.estimatedStepDelta = 8.0;
			in0.deadZonePhi = kUniformRoundingPhi;
			eng.ProcessFrame(in0, &si);

			in0.seq = 1;
			in0.isConfirmedPeak = false;
			eng.ProcessFrame(in0, &si);

			FrameProcessInput in2;
			in2.seq = 2;
			in2.receivedY = curFrame;
			in2.hasCleanSplit = true;
			in2.cleanY = curFrame;
			in2.hasStepPrior = true;
			in2.estimatedStepDelta = 8.0;
			in2.deadZonePhi = kUniformRoundingPhi;
			in2.hasAnchorComposedMotion = true;
			in2.anchorComposedMotion = mfZero;
			const FrameProcessResult r = eng.ProcessFrame(in2, &si);

			leftRej = 0;
			rightRej = 0;
			const auto& reseed = eng.AnchorReseedCells();
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx <= 2; ++cx)
					if (reseed[static_cast<size_t>(cy) * cw + cx] != 0u) ++leftRej;
				for (int cx = 5; cx < cw; ++cx)
					if (reseed[static_cast<size_t>(cy) * cw + cx] != 0u) ++rightRej;
			}
			return r;
		};

		const size_t expectedHalf = static_cast<size_t>(ch * 3);
		size_t legLeft = 0, legRight = 0, m1bLeft = 0, m1bRight = 0;
		const FrameProcessResult rLeg = runDpb(false, legLeft, legRight);
		const FrameProcessResult rM1B = runDpb(true, m1bLeft, m1bRight);

		Assert::IsTrue(rLeg.anchoredCarryUsed && rM1B.anchoredCarryUsed, L"Anchored carry must engage");
		Assert::AreEqual(expectedHalf, legLeft, L"Pre-fix gains.low negative control must reject lawful 0.5-code cells");
		Assert::AreEqual(static_cast<size_t>(0), m1bLeft, L"M1B H_L(0)=1.0 must accept lawful 0.5-code DC quant shift");
		Assert::AreEqual(expectedHalf, m1bRight, L"M1B must reject >3sigma scene luminance drift");
	}

	// =========================================================================
	// 4. Default-OFF Invariants + D3D11 WARP Shader Compile & CPU==GPU Parity
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(DefaultOffBitIdentityAndWarpShaderCompileParity)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(DefaultOffBitIdentityAndWarpShaderCompileParity)
	{
		using namespace TdV2M1SynthNs;
		// Verify default Config{} switches are strictly OFF.
		const Config defCfg{};
		Assert::IsFalse(defCfg.enableEvidenceMotionGate, L"enableEvidenceMotionGate must default to false");
		Assert::IsFalse(defCfg.enableAsymmetricBlindC, L"enableAsymmetricBlindC must default to false");

		WarpContext ctx;
		ctx.AssertReady();
		const int W = 128, H = 128, cellPx = kCanonicalBlockPx;
		const int cw = W / cellPx, ch = H / cellPx;

		TdV2Plane gt(W, H, 0.0), val(W, H, 0.0), prevP(W, H, 0.0), nextP(W, H, 0.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
			{
				gt.at(x, y) = 512.0 + MultiFreqTexture(x, y);
				prevP.at(x, y) = DeadZoneQuantize(gt.at(x, y), 512.0, 4.0);
			}
		const TdV2Plane nextBlur = GaussianBlur(gt, 2.0);
		std::mt19937 rng(42u);
		std::uniform_real_distribution<double> uN(-12.0, 12.0);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
			{
				nextP.at(x, y) = nextBlur.at(x, y) + uN(rng);
				val.at(x, y) = DeadZoneQuantize(0.55 * gt.at(x, y) + 0.45 * nextBlur.at(x, y), 512.0, 16.0);
			}

		CellMotionField mfPrev = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		CellMotionField mfNext = mfPrev;
		mfPrev.fbErrorPx.assign(static_cast<size_t>(cw * ch), 0.05);
		mfNext.fbErrorPx.assign(static_cast<size_t>(cw * ch), 0.05);
		for (int cy = 2; cy <= 5; ++cy)
			for (int cx = 2; cx <= 5; ++cx)
			{
				const size_t ci = static_cast<size_t>(cy) * cw + cx;
				mfPrev.cls[ci] = RegionMotionClass::Object;
				mfNext.cls[ci] = RegionMotionClass::Object;
				mfPrev.vx[ci] = -4.0;
				mfNext.vx[ci] = 4.0;
				if (cx == 2 || cx == 5 || cy == 2 || cy == 5)
				{
					mfPrev.fbErrorPx[ci] = 1.5;
					mfNext.fbErrorPx[ci] = 1.5;
				}
			}

		const int cW = W / 2, cH = H / 2;
		TdV2Plane cbVal(cW, cH, 0.0), crVal(cW, cH, 0.0), cbPrev(cW, cH, 0.0), crPrev(cW, cH, 0.0);
		for (int y = 0; y < cH; ++y)
			for (int x = 0; x < cW; ++x)
			{
				const double sCb = 512.0 + 0.5 * MultiFreqTexture(x * 2, y * 2);
				const double sCr = 512.0 + 0.5 * MultiFreqTexture(y * 2, x * 2);
				cbPrev.at(x, y) = DeadZoneQuantize(sCb, 512.0, 4.0);
				crPrev.at(x, y) = DeadZoneQuantize(sCr, 512.0, 4.0);
				cbVal.at(x, y) = DeadZoneQuantize(sCb, 512.0, 16.0);
				crVal.at(x, y) = DeadZoneQuantize(sCr, 512.0, 16.0);
			}
		const TdV2Plane cbNext = GaussianBlur(cbPrev, 2.0);
		const TdV2Plane crNext = GaussianBlur(crPrev, 2.0);

		for (int pIdx = 0; pIdx < 2; ++pIdx)
		{
			const Preset preset = (pIdx == 0) ? Preset::Reference : Preset::RealTime;
			for (int mIdx = 0; mIdx < 2; ++mIdx)
			{
				const bool m1On = (mIdx == 1);
				Config cfg = MakePreset(preset, Mode::On);
				cfg.enableAnchoredCarry = true;
				cfg.enableEvidenceMotionGate = m1On;
				cfg.enableAsymmetricBlindC = m1On;
				cfg.enableSmoothWarpVectors = false;

				TdV2ReferenceEngine cpuEng(cfg);
				TdV2GpuEngine gpuEng(cfg);
				ScopedEngineRelease<TdV2GpuEngine> gpuEngGuard(ctx.gpu, gpuEng);
				StandInRegistry siCpu, siGpu;

				FrameProcessInput in0;
				in0.seq = 0;
				in0.receivedY = prevP;
				in0.hasCleanSplit = true;
				in0.cleanY = prevP;
				in0.isConfirmedPeak = true;
				in0.hasStepPrior = true;
				in0.estimatedStepDelta = 8.0;
				in0.deadZonePhi = kUniformRoundingPhi;
				cpuEng.ProcessFrame(in0, &siCpu);
				Assert::IsTrue(gpuEng.ProcessFrame(ctx.gpu, ctx.dispatch, in0, nullptr, &siGpu).succeeded);

				in0.seq = 1;
				in0.isConfirmedPeak = false;
				cpuEng.ProcessFrame(in0, &siCpu);
				Assert::IsTrue(gpuEng.ProcessFrame(ctx.gpu, ctx.dispatch, in0, nullptr, &siGpu).succeeded);

				FrameProcessInput in2;
				in2.seq = 2;
				in2.receivedY = val;
				in2.hasCleanSplit = true;
				in2.cleanY = val;
				in2.hasStepPrior = true;
				in2.estimatedStepDelta = 16.0;
				in2.deadZonePhi = kDeadZonePhiInter;
				in2.zeroCoeffFraction = 0.5;
				in2.prevPeak.cleanPlane = &prevP;
				in2.prevPeak.motion = &mfPrev;
				in2.nextPeak.cleanPlane = &nextP;
				in2.nextPeak.motion = &mfNext;
				in2.hasAnchorComposedMotion = true;
				in2.anchorComposedMotion = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

				const FrameProcessResult c2 = cpuEng.ProcessFrame(in2, &siCpu);
				const GpuProcessResult g2 = gpuEng.ProcessFrame(ctx.gpu, ctx.dispatch, in2, nullptr, &siGpu);
				Assert::IsTrue(g2.succeeded, WMsg("Luma GPU failed preset=%d m1=%d: %s", pIdx, mIdx, g2.lastError.c_str()).c_str());
				Assert::IsTrue(g2.dispatchCount > 0, L"Luma GPU must execute > 0 dispatches");
				const double repairLu = MaxAbsDiff(g2.outputY, val);
				Assert::IsTrue(repairLu > 0.5, WMsg("Luma GPU repair delta too small (%.5f <= 0.5) preset=%d m1=%d", repairLu, pIdx, mIdx).c_str());
				const double maxDiffLu = MaxAbsDiff(c2.outputY, g2.outputY);
				const double luTol = (preset == Preset::Reference) ? 1e-3 : 2e-3;
				Assert::IsTrue(maxDiffLu <= luTol, WMsg("Luma CPU==GPU diff=%.6f > %.6f preset=%d m1=%d", maxDiffLu, luTol, pIdx, mIdx).c_str());

				TdV2ChromaEngine chCpu(cfg);
				TdV2ChromaGpuEngine chGpu(cfg);
				ScopedEngineRelease<TdV2ChromaGpuEngine> chGpuGuard(ctx.gpu, chGpu);
				StandInRegistry siChCpu, siChGpu;

				ChromaProcessInput ci1;
				ci1.seq = 1;
				ci1.lumaW = W;
				ci1.lumaH = H;
				ci1.deliveredFormat = DeliveredChromaFormat::Yuv420;
				ci1.codedSubsampling = ChromaSubsampling::Yuv420;
				ci1.receivedCb = cbVal;
				ci1.receivedCr = crVal;
				ci1.hasCleanSplit = true;
				ci1.cleanCb = cbVal;
				ci1.cleanCr = crVal;
				ci1.prevPeak.cleanCb = &cbPrev;
				ci1.prevPeak.cleanCr = &crPrev;
				ci1.prevPeak.lumaMotion = &mfPrev;
				ci1.nextPeak.cleanCb = &cbNext;
				ci1.nextPeak.cleanCr = &crNext;
				ci1.nextPeak.lumaMotion = &mfNext;
				ci1.hasStepPrior = true;
				ci1.estimatedStepDelta = 16.0;
				ci1.deadZonePhi = kDeadZonePhiInter;
				ci1.zeroCoeffFraction = 0.5;
				const ChromaProcessResult cc1 = chCpu.ProcessFrame(ci1, &siChCpu);
				const ChromaGpuProcessResult cg1 = chGpu.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, ci1, nullptr, &siChGpu);
				Assert::IsTrue(cg1.succeeded, WMsg("Chroma GPU failed preset=%d m1=%d: %s", pIdx, mIdx, cg1.lastError.c_str()).c_str());
				Assert::IsTrue(cg1.dispatchCount > 0, L"Chroma GPU must execute > 0 dispatches");
				const double repairCb = MaxAbsDiff(cg1.outputCb, cbVal);
				const double repairCr = MaxAbsDiff(cg1.outputCr, crVal);
				Assert::IsTrue(repairCb > 0.2 && repairCr > 0.2,
					WMsg("Chroma GPU repair delta too small (Cb=%.5f, Cr=%.5f <= 0.2) preset=%d m1=%d", repairCb, repairCr, pIdx, mIdx).c_str());
				const double maxDiffCh = (std::max)(MaxAbsDiff(cc1.outputCb, cg1.outputCb), MaxAbsDiff(cc1.outputCr, cg1.outputCr));
				const double chTol = Tests::TdV2ChromaParity::DerivedChromaFp32ParityBound(
					2,
					Tests::TdV2ChromaParity::ChromaStatsOf({ &cbVal, &crVal, &cbPrev, &crPrev, &cbNext, &crNext }),
					Tests::TdV2ChromaParity::ChromaPooledCellSamples(cfg, 2, 2));
				Assert::IsTrue(maxDiffCh <= chTol, WMsg("Chroma CPU==GPU diff=%.6f > %.6f preset=%d m1=%d", maxDiffCh, chTol, pIdx, mIdx).c_str());
			}
		}

		// BLOCKER-2 & HIGH-1: K = 2 (enableAnchoredCarry = false) sharp + blurry GPU vs CPU Luma parity (< 1e-2)
		// + EstimatedPersistentVramBytes >= AllocatedPersistentLumaVramBytes under M1B (Reference & RealTime):
		{
			const CellMotionField mfZero = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			for (int pIdx = 0; pIdx < 2; ++pIdx)
			{
				const Preset preset = (pIdx == 0) ? Preset::Reference : Preset::RealTime;
				Config cfgK2 = MakePreset(preset, Mode::On);
				cfgK2.enableAnchoredCarry = false;
				cfgK2.enableEvidenceMotionGate = true;
				cfgK2.enableAsymmetricBlindC = true;
				cfgK2.pixelBoundKappa = 3.0;

				TdV2ReferenceEngine cpuK2(cfgK2);
				TdV2GpuEngine gpuK2(cfgK2);
				ScopedEngineRelease<TdV2GpuEngine> gpuK2Guard(ctx.gpu, gpuK2);
				StandInRegistry siC, siG;

				FrameProcessInput inK2;
				inK2.seq = 1;
				inK2.receivedY = val;
				inK2.hasCleanSplit = true;
				inK2.cleanY = val;
				inK2.hasStepPrior = true;
				inK2.estimatedStepDelta = 16.0;
				inK2.deadZonePhi = kDeadZonePhiInter;
				inK2.zeroCoeffFraction = 0.5;
				inK2.prevPeak.cleanPlane = &prevP;
				inK2.prevPeak.motion = &mfZero;
				inK2.nextPeak.cleanPlane = &nextP;
				inK2.nextPeak.motion = &mfZero;

				const FrameProcessResult cK2 = cpuK2.ProcessFrame(inK2, &siC);
				const GpuProcessResult gK2 = gpuK2.ProcessFrame(ctx.gpu, ctx.dispatch, inK2, nullptr, &siG);
				Assert::IsTrue(gK2.succeeded, WMsg("K=2 Luma GPU failed preset=%d: %s", pIdx, gK2.lastError.c_str()).c_str());
				Assert::IsTrue(gK2.dispatchCount > 0, L"K=2 Luma GPU must execute > 0 dispatches");
				const double maxDiffK2 = MaxAbsDiff(cK2.outputY, gK2.outputY);
				const double k2Tol = (preset == Preset::Reference) ? 1e-3 : 2e-3;
				Assert::IsTrue(maxDiffK2 <= k2Tol, WMsg("BLOCKER-2 K=2 Luma CPU==GPU diff=%.6f > %.6f (preset=%d)", maxDiffK2, k2Tol, pIdx).c_str());

				const uint64_t estVram = TdV2GpuEngine::EstimatedPersistentVramBytes(
					W, H, cellPx, TdV2::Gpu::Detail::BandStoragePreset(cfgK2),
					false, false, true,
					cfgK2.enableTwoFrameSameRoleStatsPool, cfgK2.enableAnchoredCarry, cfgK2.chromaReuseLumaWeights,
					cfgK2.enableRegionTailoring || cfgK2.enableRegionDeband, cfgK2.enableBandRingCache,
					ShouldUseNorm16Bands(cfgK2), false, cfgK2.enableAsymmetricBlindC);
				const uint64_t actVram = gpuK2.AllocatedPersistentLumaVramBytes();
				Assert::IsTrue(estVram >= actVram, WMsg("HIGH-1 Luma VRAM estimate (%llu) < actual (%llu)",
					static_cast<unsigned long long>(estVram), static_cast<unsigned long long>(actVram)).c_str());
			}
		}

		// MEDIUM-2, HIGH-1, HIGH-2: hasStepPrior=false per-ref EB prior + zero-copy RealTime GPU history dispatch
		// (18-slot Luma kPass2EbHistoryUpdate & 36-slot Chroma kPassChromaEbHistoryUpdate) + VRAM budget +
		// 0 < betaBiPred < 1 Chroma CPU==GPU parity:
		{
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			const CellMotionField mfZero = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			auto uploadR32 = [&](const TdV2Plane& p) -> ScopedPlTex
			{
				pl_tex_params tp{}; tp.w = p.w; tp.h = p.h; tp.format = fmtR32;
				tp.sampleable = true; tp.storable = true; tp.host_writable = true;
				ScopedPlTex t(ctx.gpu, pl_tex_create(ctx.gpu, &tp));
				Assert::IsNotNull(t.tex);
				std::vector<float> buf(p.v.size());
				for (size_t i = 0; i < p.v.size(); ++i) buf[i] = static_cast<float>(p.v[i]);
				pl_tex_transfer_params xfer{}; xfer.tex = t.tex; xfer.ptr = buf.data();
				Assert::IsTrue(pl_tex_upload(ctx.gpu, &xfer));
				return t;
			};
			ScopedPlTex tValY = uploadR32(val), tPrevY = uploadR32(prevP), tNextY = uploadR32(nextP);
			pl_tex_params dpY{}; dpY.w = W; dpY.h = H; dpY.format = fmtR32; dpY.sampleable = true; dpY.storable = true;
			ScopedPlTex tOutY(ctx.gpu, pl_tex_create(ctx.gpu, &dpY));
			ScopedPlTex tOutCleanY(ctx.gpu, pl_tex_create(ctx.gpu, &dpY));
			Assert::IsNotNull(tOutY.tex);
			Assert::IsNotNull(tOutCleanY.tex);

			Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
			cfgRt.enableAnchoredCarry = false;
			cfgRt.enableEvidenceMotionGate = true;
			cfgRt.enableAsymmetricBlindC = true;
			cfgRt.enableBandRingCache = false;
			cfgRt.enableGpuCounterSummary = true;
			TdV2GpuEngine rtGpu(cfgRt);
			ScopedEngineRelease<TdV2GpuEngine> rtGpuGuard(ctx.gpu, rtGpu);
			StandInRegistry siRt;
			for (uint64_t seq = 0; seq < 3; ++seq)
			{
				GpuFrameInput gIn{};
				gIn.seq = seq; gIn.w = W; gIn.h = H;
				gIn.receivedYTex = tValY; gIn.cleanYTex = tValY; gIn.hasCleanSplit = true;
				gIn.hasStepPrior = false;
				gIn.prevPeak.cleanTex = tPrevY; gIn.prevPeak.motion = &mfZero;
				gIn.nextPeak.cleanTex = tNextY; gIn.nextPeak.motion = &mfZero;
				gIn.frameRole = QualityPattern::FrameRole::Unknown;
				GpuFrameOutput gOut{};
				gOut.outputYTex = tOutY; gOut.outputCleanTex = tOutCleanY;
				gOut.readbackCellDiagnostics = false;
				Assert::IsTrue(rtGpu.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gIn, gOut, nullptr, &siRt),
					WMsg("Zero-copy RT Luma seq=%llu failed: %s", static_cast<unsigned long long>(seq), gOut.lastError.c_str()).c_str());
			}
			const uint64_t rtEstLu = TdV2GpuEngine::EstimatedPersistentVramBytes(
				W, H, cellPx, TdV2::Gpu::Detail::BandStoragePreset(cfgRt),
				false, false, false,
				cfgRt.enableTwoFrameSameRoleStatsPool, cfgRt.enableAnchoredCarry, cfgRt.chromaReuseLumaWeights,
				cfgRt.enableRegionTailoring || cfgRt.enableRegionDeband, cfgRt.enableBandRingCache,
				ShouldUseNorm16Bands(cfgRt), false, cfgRt.enableAsymmetricBlindC);
			Assert::IsTrue(rtEstLu >= rtGpu.AllocatedPersistentLumaVramBytes(), L"Zero-copy RT Luma VRAM estimate must cover 18-slot EB history");

			TdV2Plane cbGt(cW, cH, 0.0), cbPrv(cW, cH, 0.0), cbValBp(cW, cH, 0.0);
			for (int y = 0; y < cH; ++y)
				for (int x = 0; x < cW; ++x)
				{
					cbGt.at(x, y) = 512.0 + 0.5 * MultiFreqTexture(x * 2, y * 2);
					cbPrv.at(x, y) = DeadZoneQuantize(cbGt.at(x, y), 512.0, 4.0);
				}
			TdV2Plane cbNxt = GaussianBlur(cbGt, 2.0);
			std::mt19937 rngCh(777u);
			std::uniform_real_distribution<double> uCh(-8.0, 8.0);
			for (int y = 0; y < cH; ++y)
				for (int x = 0; x < cW; ++x)
				{
					cbValBp.at(x, y) = DeadZoneQuantize(0.65 * cbGt.at(x, y) + 0.35 * cbNxt.at(x, y), 512.0, 16.0);
					cbNxt.at(x, y) += uCh(rngCh);
				}
			auto uploadRG2 = [&](const TdV2Plane& cb, const TdV2Plane& cr) -> ScopedPlTex
			{
				pl_tex_params tp{}; tp.w = cb.w; tp.h = cb.h; tp.format = fmtRG32;
				tp.sampleable = true; tp.storable = true; tp.host_writable = true;
				ScopedPlTex t(ctx.gpu, pl_tex_create(ctx.gpu, &tp));
				Assert::IsNotNull(t.tex);
				std::vector<float> buf(cb.v.size() * 2u);
				for (size_t i = 0; i < cb.v.size(); ++i) { buf[2u * i] = static_cast<float>(cb.v[i]); buf[2u * i + 1u] = static_cast<float>(cr.v[i]); }
				pl_tex_transfer_params xfer{}; xfer.tex = t.tex; xfer.ptr = buf.data();
				Assert::IsTrue(pl_tex_upload(ctx.gpu, &xfer));
				return t;
			};
			ScopedPlTex tCbVal = uploadRG2(cbValBp, cbValBp), tCbPrv = uploadRG2(cbPrv, cbPrv), tCbNxt = uploadRG2(cbNxt, cbNxt);
			pl_tex_params dpC{}; dpC.w = cW; dpC.h = cH; dpC.format = fmtRG32; dpC.sampleable = true; dpC.storable = true;
			ScopedPlTex tCbOut(ctx.gpu, pl_tex_create(ctx.gpu, &dpC));
			Assert::IsNotNull(tCbOut.tex);

			TdV2ChromaGpuEngine rtChGpu(cfgRt);
			ScopedEngineRelease<TdV2ChromaGpuEngine> rtChGpuGuard(ctx.gpu, rtChGpu);
			StandInRegistry siChRt;
			for (uint64_t seq = 0; seq < 3; ++seq)
			{
				ChromaGpuInput cgIn{};
				cgIn.seq = seq; cgIn.lumaW = W; cgIn.lumaH = H;
				cgIn.deliveredFormat = DeliveredChromaFormat::Yuv420; cgIn.codedSubsampling = ChromaSubsampling::Yuv420;
				cgIn.receivedTex = tCbVal; cgIn.cleanUvTex = tCbVal; cgIn.hasCleanSplit = true;
				cgIn.hasStepPrior = false;
				cgIn.prevPeak.cleanUvTex = tCbPrv; cgIn.prevPeak.lumaMotion = &mfZero;
				cgIn.nextPeak.cleanUvTex = tCbNxt; cgIn.nextPeak.lumaMotion = &mfZero;
				cgIn.frameRole = QualityPattern::FrameRole::Unknown;
				ChromaGpuOutput cgOut{};
				cgOut.outCodedDeltaTex = tCbOut;
				cgOut.readbackCellDiagnostics = false;
				Assert::IsTrue(rtChGpu.ProcessChromaGpu(ctx.gpu, ctx.dispatch, cgIn, cgOut, nullptr, &siChRt),
					WMsg("Zero-copy RT Chroma seq=%llu failed: %s", static_cast<unsigned long long>(seq), cgOut.lastError.c_str()).c_str());
			}
			const uint64_t rtEstCh = TdV2ChromaGpuEngine::EstimatedPersistentVramBytes(
				W, H, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfgRt, true, false);
			Assert::IsTrue(rtEstCh >= rtChGpu.AllocatedPersistentVramBytes(), L"Zero-copy RT Chroma VRAM estimate must cover 36-slot EB history");

			// HIGH-2: 0 < betaBiPred < 1 Chroma CPU==GPU parity under M1B (hasStepPrior = false):
			Config cfgChPar = MakePreset(Preset::Reference, Mode::On);
			cfgChPar.enableAsymmetricBlindC = true;
			cfgChPar.enableEvidenceMotionGate = true;
			TdV2ChromaEngine chParCpu(cfgChPar);
			TdV2ChromaGpuEngine chParGpu(cfgChPar);
			ScopedEngineRelease<TdV2ChromaGpuEngine> chParGpuGuard(ctx.gpu, chParGpu);
			StandInRegistry siCp, siGp;
			ChromaProcessInput cpi{};
			cpi.seq = 1; cpi.lumaW = W; cpi.lumaH = H;
			cpi.deliveredFormat = DeliveredChromaFormat::Yuv420; cpi.codedSubsampling = ChromaSubsampling::Yuv420;
			cpi.receivedCb = cbValBp; cpi.receivedCr = cbValBp;
			cpi.hasCleanSplit = true; cpi.cleanCb = cbValBp; cpi.cleanCr = cbValBp;
			cpi.prevPeak.cleanCb = &cbPrv; cpi.prevPeak.cleanCr = &cbPrv; cpi.prevPeak.lumaMotion = &mfZero;
			cpi.nextPeak.cleanCb = &cbNxt; cpi.nextPeak.cleanCr = &cbNxt; cpi.nextPeak.lumaMotion = &mfZero;
			cpi.hasStepPrior = false;
			const ChromaProcessResult cprC = chParCpu.ProcessFrame(cpi, &siCp);
			const ChromaGpuProcessResult cprG = chParGpu.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, cpi, nullptr, &siGp);
			Assert::IsTrue(cprG.succeeded, WMsg("HIGH-2 Chroma GPU parity run failed: %s", cprG.lastError.c_str()).c_str());
			Assert::IsTrue(cprG.dispatchCount > 0, L"HIGH-2 Chroma GPU must execute > 0 dispatches");
			const double maxChParDiff = (std::max)(MaxAbsDiff(cprC.outputCb, cprG.outputCb), MaxAbsDiff(cprC.outputCr, cprG.outputCr));
			const double chParTol = Tests::TdV2ChromaParity::DerivedChromaFp32ParityBound(
				2,
				Tests::TdV2ChromaParity::ChromaStatsOf({ &cbValBp, &cbPrv, &cbNxt }),
				Tests::TdV2ChromaParity::ChromaPooledCellSamples(cfgChPar, 2, 2));
			Assert::IsTrue(maxChParDiff <= chParTol, WMsg("HIGH-2 Chroma partial-BiPred CPU==GPU diff=%.6f > %.6f", maxChParDiff, chParTol).c_str());
		}

		// Chroma GPU kPassChromaAnchorVeto M1B-4 (0.5-code lawful shift accepted vs 6.0-code drift rejected):
		{
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			auto uploadRG = [&](const TdV2Plane& cb, const TdV2Plane& cr) -> ScopedPlTex
			{
				pl_tex_params tp{};
				tp.w = cb.w; tp.h = cb.h; tp.format = fmtRG32;
				tp.sampleable = true; tp.storable = true; tp.host_writable = true;
				ScopedPlTex t(ctx.gpu, pl_tex_create(ctx.gpu, &tp));
				Assert::IsNotNull(t.tex);
				std::vector<float> buf(cb.v.size() * 2u, 0.0f);
				for (size_t i = 0; i < cb.v.size(); ++i)
				{
					buf[2u * i] = static_cast<float>(cb.v[i]);
					buf[2u * i + 1u] = static_cast<float>(cr.v[i]);
				}
				pl_tex_transfer_params xfer{};
				xfer.tex = t.tex; xfer.ptr = buf.data();
				Assert::IsTrue(pl_tex_upload(ctx.gpu, &xfer));
				return t;
			};
			TdV2Plane ancCb(cW, cH, 0.0), curCb(cW, cH, 0.0);
			for (int y = 0; y < cH; ++y)
				for (int x = 0; x < cW; ++x)
				{
					ancCb.at(x, y) = 512.0 + 24.0 * std::sin(2.0 * kPi * (x * 0.25 + y * 0.17));
					curCb.at(x, y) = ancCb.at(x, y) + ((x < cW / 2) ? 0.5 : 6.0);
				}
			ScopedPlTex tAnc = uploadRG(ancCb, ancCb);
			ScopedPlTex tCur = uploadRG(curCb, curCb);
			pl_tex_params dpOut{}; dpOut.w = cW; dpOut.h = cH; dpOut.format = fmtRG32; dpOut.sampleable = true; dpOut.storable = true;
			ScopedPlTex tOutD(ctx.gpu, pl_tex_create(ctx.gpu, &dpOut));
			Assert::IsNotNull(tOutD.tex);
			const CellMotionField mfZero = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			for (int mIdx = 0; mIdx < 2; ++mIdx)
			{
				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableDpbDetailBankV2 = true;
				cfg.enableAnchoredCarry = true;
				cfg.pixelBoundKappa = 1.0;
				cfg.enableAsymmetricBlindC = (mIdx == 1);
				TdV2ChromaGpuEngine chAncGpu(cfg);
				ScopedEngineRelease<TdV2ChromaGpuEngine> chAncGpuGuard(ctx.gpu, chAncGpu);
				StandInRegistry si;
				ChromaGpuInput g0{};
				g0.seq = 0; g0.lumaW = W; g0.lumaH = H;
				g0.deliveredFormat = DeliveredChromaFormat::Yuv420; g0.codedSubsampling = ChromaSubsampling::Yuv420;
				g0.receivedTex = tAnc; g0.cleanUvTex = tAnc; g0.hasCleanSplit = true; g0.isAnchorFrame = true;
				g0.hasStepPrior = true; g0.estimatedStepDelta = 8.0; g0.deadZonePhi = kUniformRoundingPhi;
				ChromaGpuOutput o0{}; o0.outCodedDeltaTex = tOutD; o0.readbackCellDiagnostics = true;
				Assert::IsTrue(chAncGpu.ProcessChromaGpu(ctx.gpu, ctx.dispatch, g0, o0, nullptr, &si));

				ChromaGpuInput g1 = g0;
				g1.seq = 1; g1.isAnchorFrame = false; g1.receivedTex = tCur; g1.cleanUvTex = tCur;
				g1.hasAnchorMotion = true; g1.anchorLumaMotion = &mfZero;
				ChromaGpuOutput o1{}; o1.outCodedDeltaTex = tOutD; o1.readbackCellDiagnostics = true;
				Assert::IsTrue(chAncGpu.ProcessChromaGpu(ctx.gpu, ctx.dispatch, g1, o1, nullptr, &si));
				if (mIdx == 0)
					Assert::IsTrue(o1.anchorHeldOutVetoCells >= 48u, L"Legacy Chroma anchor veto must reject lawful 0.5-code cells");
				else
					Assert::IsTrue(o1.anchorHeldOutVetoCells >= 24u && o1.anchorHeldOutVetoCells <= 40u,
						L"M1B Chroma anchor veto must accept lawful left half and reject drift right half");
			}
		}

		// Standalone kPassAnchorHeldOutCheck WARP compile & dispatch check:
		{
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R16);
			auto mkTex = [&](int tw, int th, pl_fmt f, bool storable) -> ScopedPlTex
			{
				pl_tex_params tp{};
				tp.w = tw; tp.h = th; tp.format = f; tp.sampleable = true; tp.storable = storable;
				ScopedPlTex t(ctx.gpu, pl_tex_create(ctx.gpu, &tp));
				Assert::IsNotNull(t.tex);
				return t;
			};
			ScopedPlTex tCur = mkTex(64, 64, fmtRGBA32, false);
			ScopedPlTex tRef0 = mkTex(64, 64, fmtRGBA32, false);
			ScopedPlTex tRef1 = mkTex(64, 64, fmtRGBA32, false);
			ScopedPlTex tRef2 = mkTex(64, 64, fmtRGBA32, false);
			ScopedPlTex tFlg = mkTex(64, 64, fmtR16, false);
			ScopedPlTex tPri = mkTex(4, 4, fmtRGBA32, false);
			ScopedPlTex tBarIn = mkTex(4, 4, fmtR32, false);
			ScopedPlTex tBarOut = mkTex(4, 4, fmtR32, true);
			ScopedPlTex tMg = mkTex(12, 4, fmtRGBA32, false);
			std::string hdr = "#define TD_W 64\n#define TD_H 64\n#define TD_CW 4\n#define TD_CH 4\n#define TD_CELL_PX 16\n"
			                  "#define TD_HALF_W 32\n#define TD_HALF_H 32\n"
			                  "#define TD_COMPACT_BANDS 0\n#define TD_GAIN_LOW 0.01273\n"
			                  "#define TD_STEP_SCALE_MIN 0.0625\n#define TD_STEP_SCALE_MAX 16.0\n";
			hdr += Shaders::kCoreHelpers;
			hdr += Shaders::kBandFetchHelpers;
			hdr += Shaders::kPassAnchorHeldOutHeader;
			pl_shader_desc dAho[9] = {
				VpvGpu::Sampled("cur_bands", tCur), VpvGpu::Sampled("ref_bands_0", tRef0),
				VpvGpu::Sampled("ref_bands_1", tRef1), VpvGpu::Sampled("ref_bands_2", tRef2),
				VpvGpu::Sampled("ref_flags", tFlg), VpvGpu::Sampled("cell_prior", tPri),
				VpvGpu::Sampled("motion_gate_in", tMg), VpvGpu::Sampled("anchor_barred_in", tBarIn),
				VpvGpu::Storage("anchor_barred_out", tBarOut)
			};
			float f0 = 0.0f, f64 = 64.0f, f32 = 32.0f, f1 = 1.0f, f2 = 2.0f, fQ = 1.0f / 12.0f;
			pl_shader_var vars[15] = {
				VpvGpu::Var("u_ax0", &f0), VpvGpu::Var("u_ay0", &f0), VpvGpu::Var("u_ax1", &f64), VpvGpu::Var("u_ay1", &f64),
				VpvGpu::Var("u_hax0", &f0), VpvGpu::Var("u_hay0", &f0), VpvGpu::Var("u_hax1", &f32), VpvGpu::Var("u_hay1", &f32),
				VpvGpu::Var("u_anchor_ref_idx", &f0), VpvGpu::Var("u_mid_noise_floor", &fQ),
				VpvGpu::Var("u_a2_total_var", &f2), VpvGpu::Var("u_base_quant_var", &fQ),
				VpvGpu::Var("u_cell_prior_has_step_scale", &f0), VpvGpu::Var("u_kappa", &f1),
				VpvGpu::Var("u_enable_asym_blind_c", &f1)
			};
			Assert::IsTrue(
				VpvGpu::Pass(ctx.dispatch, "td_v2_m1_anchor_held_out", hdr, Shaders::kPassAnchorHeldOutCheck, dAho, 9, vars, 15, 4, 4, 0, 16, 16),
				L"Standalone kPassAnchorHeldOutCheck must compile and dispatch cleanly on D3D11 WARP");
		}
		ctx.AssertCleanLog();
	}
};

} // namespace Tests
