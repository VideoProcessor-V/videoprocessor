// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 - P6-TD-TESTS independent oracles (tests only; P6-TD-TESTS specification).
// Every bar is derived in a comment from stated inputs (FP32 unit roundoff, band tap counts, norm16 LSB, settings), and
// every test carries an in-test negative control that drives PRODUCTION code with a deliberately broken input which must
// violate the same bar.
//   1. K3ChromaAnchorSlotParityAgainstCpuCanvasAcrossReuseModes     (test-sweep-2 08 N3 = audit-td-grain #5)
//   2. ChromaNorm16BandStorageParityAcross420And422HalfLAndLean      (08 N5 = audit-td-grain #3)
//   3. ChromaGuardCounterEqualsUniqueCbCrCellUnionOnCpuAndGpu        (08 N2, OD-10)
//   4. ChromaPerCornerHuberEngagedParityAcrossKneeSpanningResiduals  (08 N10 = audit-td-grain #2, C3 Huber knee)
// All four run on D3D11 WARP (Category GpuWarp).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2P6OracleNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;

	// FP32 unit roundoff u = 2^-24 (IEEE binary32, round to nearest).
	constexpr double kFp32UnitRoundoff = 5.9604644775390625e-8;

	// Tail multiplier of the probabilistic FP32 rounding model: P(|e| > 6 sd) ~ 2e-9 per compared value, below 1e-4 over
	// every value compared in this file (< 5e4 values), so a fluke cannot turn a test red.
	constexpr double kFp32TailZ = 6.0;

	// Largest 2D L1 norm of the Catmull-Rom warp weights: 1D maximum at t = 0.5 is |-1/16| + 9/16 + 9/16 + |-1/16| = 1.25,
	// separable 2D = 1.25^2. Bilinear (L1 = 1) is covered by the same ceiling.
	constexpr double kCatmullRom2dL1 = 1.5625;

	// Amplitude of the uniform dither added to every reference plane by the fixtures below (mirrors TdV2GpuWarpTests Part B).
	constexpr double kRefDither = 0.6;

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

	struct WarpCtx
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
				auto* self = static_cast<WarpCtx*>(priv);
				if (self->capturedLog.size() < 65536u)
				{
					self->capturedLog += msg;
					self->capturedLog += "\n";
				}
			}
		}

		WarpCtx()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &WarpCtx::OnPlLog;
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

		~WarpCtx()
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
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			Assert::IsNotNull(gpu, L"WARP pl_d3d11->gpu is null");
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

		WarpCtx(const WarpCtx&) = delete;
		WarpCtx& operator=(const WarpCtx&) = delete;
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

	struct ChromaGuard
	{
		pl_gpu gpu = nullptr;
		TdV2ChromaGpuEngine engine;
		ChromaGuard(pl_gpu g, const Config& cfg) : gpu(g), engine(cfg) {}
		~ChromaGuard() { engine.Release(gpu); }
		ChromaGuard(const ChromaGuard&) = delete;
		ChromaGuard& operator=(const ChromaGuard&) = delete;
	};

	static std::wstring Msg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.Empty() || a.w != b.w || a.h != b.h)
			return std::numeric_limits<double>::infinity();
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
		{
			const double d = std::fabs(a.v[i] - b.v[i]);
			if (!std::isfinite(d))
				return std::numeric_limits<double>::infinity();
			m = (std::max)(m, d);
		}
		return m;
	}

	// Value statistics over a set of planes: largest |value| and full value range (max - min).
	struct PlaneStats
	{
		double maxAbs = 0.0;
		double range = 0.0;
	};

	static PlaneStats StatsOf(const std::vector<const TdV2Plane*>& planes)
	{
		double lo = std::numeric_limits<double>::infinity();
		double hi = -std::numeric_limits<double>::infinity();
		for (const TdV2Plane* p : planes)
		{
			for (double v : p->v)
			{
				lo = (std::min)(lo, v);
				hi = (std::max)(hi, v);
			}
		}
		PlaneStats s;
		s.maxAbs = (std::max)(std::fabs(lo), std::fabs(hi));
		s.range = hi - lo;
		return s;
	}

	static int BandTapCount(double sigma)
	{
		return static_cast<int>(VpUnit::BandFromBase::Taps<double>(sigma, 3.0, true, 0.0).size());
	}

	// Coded samples that feed one cell's pooled moments: coded pixels per luma cell x the largest band pooling window.
	static int PooledCellSamples(const Config& cfg, int cSubX, int cSubY)
	{
		const int cellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
		int maxR = 0;
		for (int b = 0; b < 3; ++b)
			maxR = (std::max)(maxR, cfg.PoolRadiusForBand(b));
		const int win = 2 * maxR + 1;
		return (cellPx / cSubX) * (cellPx / cSubY) * win * win;
	}

	// ---------------------------------------------------------------------------------------------------------------
	// Derived CPU (FP64) vs GPU (FP32) chroma output parity bound. Probabilistic rounding model (Higham): each FP32
	// rounding error is independent, |e| <= u|x|, variance (u|x|)^2 / 3.
	//   (a) band evaluation, per band, BandFromBase taps (sigmaFine 1.0, sigmaBase 2.5, radius ceil(3 sigma)):
	//       L = G_base (two separable passes, 2 tB adds); M = G_fine - G_base (2 tF + 2 tB); H = x - G_fine (2 tF + 1).
	//       All taps are positive and normalised, so every partial sum is bounded by maxAbs. C3 forms diff = cur - ref,
	//       doubling the variance; td_solve_convex (TdV2ChromaGpu.cpp:2963) and the bilinear corner mix keep
	//       sum_k wEff <= 1, so a weighted sum of diffs has at most one diff's variance.
	//   (b) |band diff| ceiling D: warped ref = Catmull-Rom mix of values with 2D L1 <= 1.5625, so
	//       |cur - warp(ref)| <= (1 + 1.5625) * range / 2, and every band filter has L1 gain <= 2.
	//   (c) C3 accumulation: 3 bands x 4 corners x K refs + 3 band sums, each |term| <= D.
	//   (d) weights: FP32 cell moments are sums of n pooled products; relative sd of a recursive n-term positive sum is
	//       u * sqrt(n) / 3, a first-order weight change dw = w * dC / C multiplies |diff| <= D, sum_k w <= 1, 3 bands.
	//   (e) the final FP32 store of rec + delta (one rounding at maxAbs) and the FP32 upload of every input sample.
	// bound = z * sqrt(var_a + var_c + var_d + var_e).
	// ---------------------------------------------------------------------------------------------------------------
	static double DerivedChromaFp32ParityBound(int refK, const PlaneStats& st, int pooledSamples)
	{
		const double u = kFp32UnitRoundoff;
		const int tF = BandTapCount(VpUnit::BandFromBase::kSigmaFine);
		const int tB = BandTapCount(VpUnit::BandFromBase::kSigmaBase);
		const double nBandOps = static_cast<double>(2 * tB) + static_cast<double>(2 * tF + 2 * tB) + static_cast<double>(2 * tF + 1);
		const double unitVar = (u * st.maxAbs) * (u * st.maxAbs) / 3.0;
		const double bandDiffMax = 2.0 * (1.0 + kCatmullRom2dL1) * st.range / 2.0;
		const double varBands = 2.0 * nBandOps * unitVar;
		const double nC3 = static_cast<double>(3 * 4 * refK + 3);
		const double varC3 = nC3 * (u * bandDiffMax) * (u * bandDiffMax) / 3.0;
		const double varWeights = static_cast<double>(pooledSamples) * (u * bandDiffMax) * (u * bandDiffMax) / 3.0;
		const double varStoreAndUpload = 2.0 * unitVar;
		return kFp32TailZ * std::sqrt(varBands + varC3 + varWeights + varStoreAndUpload);
	}

	// ---------------------------------------------------------------------------------------------------------------
	// Derived extra GPU error from SC-06 norm16 band STORAGE (RG16 L, RGBA16 MH and bandTmp). Like luma
	// kNorm16ParityBound (TdV2Pass3RedTeamTests.cpp:2879-2880) it starts from the band LSB of the production map
	// (TdV2Shaders.cpp:86-104):
	//   lsbL = 1.5 * peak / 65535 (td_unpack_band_l step), lsbS = 0.75 * peak / 32767 (td_unpack_band_s step);
	//   UNORM round-to-nearest -> |e| <= lsb / 2 per stored value.
	//   C3 reads, per band, diff = stored cur - stored ref -> <= lsb: L on the l-map; M and H on the s-map; with half-L
	//   (TD_CH_HALF_L) MH.xy holds G_fine on the l-map and L is subtracted (td_ch_unpack_mh, TdV2ChromaGpu.cpp:3452-3461)
	//   -> 2 * lsbL for M; the half-res L fetch is a bilinear mix of stored values (weights sum 1) -> lsbL.
	//   sum_k wEff <= 1 keeps each band's delta error at that band's read error.
	//   C2 weights read the same stored bands: C = mean(d^2), dC <= sqrt(C) * lsb (first order), so
	//   |dw * diff| <= w * dC / sqrt(C) <= w * lsb -> one more read allowance per band.
	//   C4 Layer-4 add-back frac * (inH - outH) with the fine difference staged in RGBA16 bandTmp (td_ch_pack_tmp, l-map),
	//   frac <= 1 -> lsbL.
	// ---------------------------------------------------------------------------------------------------------------
	static double DerivedChromaNorm16StorageBound(int sourceBits, bool halfL)
	{
		const double peak = PeakCodeForBits(sourceBits);
		const double lsbL = 1.5 * peak / 65535.0;
		const double lsbS = 0.75 * peak / 32767.0;
		const double readL = lsbL;
		const double readM = halfL ? 2.0 * lsbL : lsbS;
		const double readH = lsbS;
		const double reads = readL + readM + readH;
		const double weightReads = reads;
		const double guardRead = lsbL;
		return reads + weightReads + guardRead;
	}

	static bool UploadUvPair(pl_gpu gpu, pl_tex& tex, const TdV2Plane& cb, const TdV2Plane& cr)
	{
		if (cb.Empty() || cb.w != cr.w || cb.h != cr.h)
			return false;
		const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		if (!Detail::EnsureTex(gpu, tex, cb.w, cb.h, fmt, true, false, true, false))
			return false;
		std::vector<float> buf(cb.v.size() * 2u, 0.0f);
		for (size_t i = 0; i < cb.v.size(); ++i)
		{
			buf[i * 2u + 0u] = static_cast<float>(cb.v[i]);
			buf[i * 2u + 1u] = static_cast<float>(cr.v[i]);
		}
		return Detail::UploadFloats(gpu, tex, buf.data());
	}

	static bool EnsureChromaOutputs(pl_gpu gpu, OwnedTex& codedDelta, OwnedTex& delivUv, int cW, int cH)
	{
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		return Detail::EnsureTex(gpu, codedDelta.tex, cW, cH, fmtRG32, true, true, false, true) &&
		       Detail::EnsureTex(gpu, delivUv.tex, cW, cH, fmtRGBA32, true, true, false, true);
	}

	static bool DownloadDeliveredUv(pl_gpu gpu, pl_tex tex, int w, int h, TdV2Plane& outCb, TdV2Plane& outCr)
	{
		std::vector<float> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
		if (!Detail::DownloadFloats(gpu, tex, buf.data()))
			return false;
		outCb = TdV2Plane(w, h, 0.0);
		outCr = TdV2Plane(w, h, 0.0);
		for (size_t i = 0; i < outCb.v.size(); ++i)
		{
			outCb.v[i] = static_cast<double>(buf[i * 4u + 0u]);
			outCr.v[i] = static_cast<double>(buf[i * 4u + 1u]);
		}
		return true;
	}

	using CellArr = std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>;

	struct LumaExports
	{
		CellArr weights;
		CellArr diagC;
		RefRole roles[kMaxBlendRefs] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::PrevPeak2, RefRole::Carry };
		int activeCount = 0;
	};

	// Test-constructed luma exports handed IDENTICALLY to the CPU and GPU chroma engines (inputs, not outputs), so the
	// chroma reuse/lean paths are compared without any luma-engine parity in the loop. Per band the weights over the K
	// active slots sum to at most 1.2 * (0.40 - 0.08 b) < 1 (a valid convex post-gate set); diagC is a positive per-cell
	// variance (2.6 .. 7.8 codes^2), so the lean Huber knee 9 * diagC sits inside the fixtures' residual range.
	static LumaExports MakeLumaExports(int cw, int ch, int activeK)
	{
		LumaExports lx;
		lx.activeCount = activeK;
		const size_t n = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		for (int b = 0; b < 3; ++b)
		{
			for (int k = 0; k < kMaxBlendRefs; ++k)
			{
				lx.weights[b][k].assign(n, 0.0);
				lx.diagC[b][k].assign(n, 0.0);
				if (k >= activeK)
					continue;
				for (size_t ci = 0; ci < n; ++ci)
				{
					const double phase = static_cast<double>(ci) + static_cast<double>(k);
					const double ripple = 1.0 + 0.2 * std::sin(0.7 * phase);
					lx.weights[b][k][ci] = (0.40 - 0.08 * b) / static_cast<double>(activeK) * ripple;
					lx.diagC[b][k][ci] = (6.0 - 1.5 * b) * (1.0 + 0.3 * std::cos(0.5 * phase));
				}
			}
		}
		return lx;
	}

	// Same 3*cw x ch RGBA32F layout as TdV2ChromaGpuEngine::ProcessChromaPlanes' lumaCellWeights upload (.xyz = slots 0..2).
	static bool UploadCellArrTex(pl_gpu gpu, pl_tex& tex, const CellArr& arr, int cw, int ch)
	{
		const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		if (!Detail::EnsureTex(gpu, tex, 3 * cw, ch, fmt, true, false, true, false))
			return false;
		std::vector<float> buf(static_cast<size_t>(3 * cw) * static_cast<size_t>(ch) * 4u, 0.0f);
		for (int b = 0; b < 3; ++b)
		{
			for (int k = 0; k < 3; ++k)
			{
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const size_t src = static_cast<size_t>(cy) * static_cast<size_t>(cw) + static_cast<size_t>(cx);
						const size_t dst = static_cast<size_t>(cy) * static_cast<size_t>(3 * cw) + static_cast<size_t>(b * cw + cx);
						buf[dst * 4u + static_cast<size_t>(k)] = static_cast<float>(arr[b][k][src]);
					}
				}
			}
		}
		return Detail::UploadFloats(gpu, tex, buf.data());
	}

	static double SceneCb(double lx, double ly)
	{
		return 512.0 + 48.0 * std::sin(2.0 * kPi * lx / 38.0 + 0.2)
		             + 16.0 * std::cos(2.0 * kPi * lx / 11.0)
		             + 8.0 * std::sin(2.0 * kPi * (lx / 5.4 + ly / 18.0));
	}

	static double SceneCr(double lx, double ly)
	{
		return 512.0 - 44.0 * std::cos(2.0 * kPi * ly / 34.0 - 0.3)
		             + 15.0 * std::sin(2.0 * kPi * ly / 10.2)
		             - 9.0 * std::cos(2.0 * kPi * (ly / 5.2 - lx / 17.0));
	}

	static TdV2Plane AddDither(const TdV2Plane& base, uint32_t seed)
	{
		TdV2Plane out = base;
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> ud(-kRefDither, kRefDither);
		for (double& v : out.v)
			v += ud(rng);
		return out;
	}

	struct UvFixture
	{
		int lumaW = 0;
		int lumaH = 0;
		int cellPx = kCanonicalBlockPx;
		int cw = 0;
		int ch = 0;
		int cW = 0;
		int cH = 0;
		int subX = 1;
		int subY = 1;
		DeliveredChromaFormat fmt = DeliveredChromaFormat::Yuv420;
		ChromaSubsampling sub = ChromaSubsampling::Yuv420;
		SitingSpec siting = SitingSpec::Left();
		TdV2Plane masterCb, masterCr, curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		CellMotionField prevMf, nextMf, zeroMf;
	};

	// Panning textured chroma (same scene, pan and coded-damage pattern as TdV2GpuWarpTests Part B). The damage pattern
	// is multiplied per luma cell by a log-spaced scale in [scaleLo, scaleHi] (cells visited in a scrambled order so
	// neighbouring cells differ), which spreads the C3 residuals across the Huber knee when scaleHi / scaleLo is large.
	static UvFixture BuildPanFixture(int lumaW, int lumaH, DeliveredChromaFormat fmt, const SitingSpec& siting,
	                                 double scaleLo, double scaleHi, uint32_t seed)
	{
		UvFixture f;
		f.lumaW = lumaW;
		f.lumaH = lumaH;
		f.fmt = fmt;
		f.sub = DeliveredSubsampling(fmt);
		f.siting = siting;
		f.subX = SubsampleX(f.sub);
		f.subY = SubsampleY(f.sub);
		f.cw = lumaW / f.cellPx;
		f.ch = lumaH / f.cellPx;
		f.cW = lumaW / f.subX;
		f.cH = lumaH / f.subY;
		const double panX = 1.0;
		const double panY = -0.5;
		f.prevMf = CellMotionField::Uniform(f.cw, f.ch, -panX, -panY, -panX, -panY, RegionMotionClass::Camera);
		f.nextMf = CellMotionField::Uniform(f.cw, f.ch, +panX, +panY, +panX, +panY, RegionMotionClass::Camera);
		f.zeroMf = CellMotionField::Uniform(f.cw, f.ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);

		f.masterCb = TdV2Plane(f.cW, f.cH, 0.0);
		f.masterCr = TdV2Plane(f.cW, f.cH, 0.0);
		f.curCb = TdV2Plane(f.cW, f.cH, 0.0);
		f.curCr = TdV2Plane(f.cW, f.cH, 0.0);
		TdV2Plane prevCbBase(f.cW, f.cH, 0.0), prevCrBase(f.cW, f.cH, 0.0);
		TdV2Plane nextCbBase(f.cW, f.cH, 0.0), nextCrBase(f.cW, f.cH, 0.0);
		const int nCells = f.cw * f.ch;
		for (int cy = 0; cy < f.cH; ++cy)
		{
			const double ly = siting.CodedToLumaY(static_cast<double>(cy), f.subY);
			const int mcy = (std::max)(0, (std::min)(f.ch - 1, static_cast<int>(std::floor(ly)) / f.cellPx));
			for (int cx = 0; cx < f.cW; ++cx)
			{
				const double lx = siting.CodedToLumaX(static_cast<double>(cx), f.subX);
				const int mcx = (std::max)(0, (std::min)(f.cw - 1, static_cast<int>(std::floor(lx)) / f.cellPx));
				const int scrambled = ((mcy * f.cw + mcx) * 7) % nCells;
				const double t = nCells > 1 ? static_cast<double>(scrambled) / static_cast<double>(nCells - 1) : 0.0;
				const double scale = scaleLo * std::pow(scaleHi / scaleLo, t);

				f.masterCb.at(cx, cy) = SceneCb(lx - panX, ly - panY);
				f.masterCr.at(cx, cy) = SceneCr(lx - panX, ly - panY);
				prevCbBase.at(cx, cy) = SceneCb(lx, ly);
				prevCrBase.at(cx, cy) = SceneCr(lx, ly);
				nextCbBase.at(cx, cy) = SceneCb(lx - 2.0 * panX, ly - 2.0 * panY);
				nextCrBase.at(cx, cy) = SceneCr(lx - 2.0 * panX, ly - 2.0 * panY);
				const double errCb = -4.5 * std::cos(2.0 * kPi * cy / 24.0) - 2.0 * std::cos(2.0 * kPi * cx / 3.5);
				const double errCr = +4.5 * std::sin(2.0 * kPi * cx / 24.0) + 2.0 * std::sin(2.0 * kPi * cy / 3.5);
				f.curCb.at(cx, cy) = f.masterCb.at(cx, cy) + scale * errCb;
				f.curCr.at(cx, cy) = f.masterCr.at(cx, cy) + scale * errCr;
			}
		}
		f.prevCb = AddDither(prevCbBase, seed + 1u);
		f.prevCr = AddDither(prevCrBase, seed + 2u);
		f.nextCb = AddDither(nextCbBase, seed + 3u);
		f.nextCr = AddDither(nextCrBase, seed + 4u);
		return f;
	}

	static ChromaProcessInput MakeCpuInput(const UvFixture& f, uint64_t seq, const TdV2Plane& cleanCb, const TdV2Plane& cleanCr)
	{
		ChromaProcessInput in{};
		in.seq = seq;
		in.deliveredFormat = f.fmt;
		in.codedSubsampling = f.sub;
		in.siting = f.siting;
		in.lumaW = f.lumaW;
		in.lumaH = f.lumaH;
		in.activeRect = ActiveRect::Full(f.lumaW, f.lumaH);
		in.receivedCb = cleanCb;
		in.receivedCr = cleanCr;
		in.cleanCb = cleanCb;
		in.cleanCr = cleanCr;
		in.hasCleanSplit = true;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 40.0;
		return in;
	}

	static ChromaGpuInput MakeGpuInput(const UvFixture& f, uint64_t seq, pl_tex cleanTex)
	{
		ChromaGpuInput in{};
		in.seq = seq;
		in.lumaW = f.lumaW;
		in.lumaH = f.lumaH;
		in.deliveredFormat = f.fmt;
		in.codedSubsampling = f.sub;
		in.siting = f.siting;
		in.activeRect = ActiveRect::Full(f.lumaW, f.lumaH);
		in.receivedTex = cleanTex;
		in.cleanUvTex = cleanTex;
		in.hasCleanSplit = true;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 40.0;
		return in;
	}
}

	TEST_CLASS(TdV2P6OracleTests)
	{
	public:
		// =========================================================================================================
		// 1. K = 3 chroma: the TD_REF_K > 2 slot-2 (DPB anchor, RefRole::PrevPeak2) C3 branches against the untouched
		//    CPU 4:4:4 anchor canvas, for reuseLumaWeights OFF, non-lean reuse and lean reuse.
		//
		//    Oracle decision (read from the code, TdV2GpuWarpTests.cpp:7177 vs :7413-7424):
		//    - The :7177 claim HOLDS for the anchor samples: with TopLeftType2 the coded site (cx, cy) maps to the exact
		//      integer luma site (2cx, 2cy); AccumulateAnchorFrame (TdV2Chroma.cpp:782-812) splats it with weight 1 at
		//      fx = fy = 0, and SampleAtCodedGrid (:1246-1293) reads it back at the same integer site with zero motion
		//      (bicubic/bilinear at an integer position returns the stored value), so the CPU canvas reproduces the GPU's
		//      coded-grid chromaAnchorUvTex_ 1:1.
		//    - The skip reason at :7413-7424 misattributes the mismatch. The CPU-only difference is the CHR-HIGH-4 per-cell
		//      held-out veto on the anchor ref (TdV2Chroma.cpp:2740-2809: mid-band NCC and coarse-band mean test), which
		//      the GPU chroma engine does not implement. Part B's anchor (master + dither vs current with a 4.5-code
		//      low-frequency bias) can trip that veto, so CPU and GPU diverge there for a reason unrelated to the grid.
		//    - The alternative oracle "same shader with TD_REF_K undefined" is VACUOUS for K = 3: kPassChromaBlendHeader
		//      defaults TD_REF_K to 3 (TdV2ChromaGpu.cpp:3104-3106), so the unspecialised text is the K = 3 text.
		//    Therefore the oracle is CPU parity on a fixture for which the held-out veto provably passes in every cell:
		//    anchor = current clean + a Nyquist checkerboard (H band only). Its L band equals the current L band (the
		//    Gaussian response at Nyquist is exp(-sigma^2 pi^2 / 2) < 1e-13 for sigma 2.5), so the coarse mean test sees
		//    a ~0 difference, and its M band differs by < 2 * 0.0072 * a, so the mid-band NCC stays ~1 (> nccMin <= 0.5).
		//    The H-band checker keeps the slot-2 diff non-zero, so slot 2 contributes.
		//
		//    Bar: DerivedChromaFp32ParityBound(K = 3) (derivation above; ~3.8e-3 codes for this fixture).
		//    Old form: K = 3 parity was skipped ("finite", "differs from K=2 by > 1e-3", "MSE <= 1.05 K2").
		//    Mutants caught: slot 2 reading ref_l_1 / ref_mh_1, mg2 or wSlot2 mis-indexed, a missing #if TD_REF_K > 2 term.
		//    Negative control: GPU anchor bank seeded with the anchor + a 3-code M-band pattern while the CPU canvas keeps
		//    the clean anchor; the K = 3 output must then exceed the same bar (production C3 slot-2 path, broken input).
		// =========================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(K3ChromaAnchorSlotParityAgainstCpuCanvasAcrossReuseModes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(K3ChromaAnchorSlotParityAgainstCpuCanvasAcrossReuseModes)
		{
			using namespace TdV2P6OracleNs;
			WarpCtx ctx;
			ctx.AssertReady();
			const int lumaW = 96;
			const int lumaH = 96;
			const UvFixture fx = BuildPanFixture(lumaW, lumaH, DeliveredChromaFormat::Yuv420, SitingSpec::TopLeftType2(), 1.0, 1.0, 31000u);

			const double kCheckerCb = 2.0;
			const double kCheckerCr = 1.5;
			const double kPerturbAmp = 3.0;
			TdV2Plane ancCb = fx.curCb;
			TdV2Plane ancCr = fx.curCr;
			TdV2Plane ancPertCb = fx.curCb;
			for (int cy = 0; cy < fx.cH; ++cy)
			{
				for (int cx = 0; cx < fx.cW; ++cx)
				{
					const double s = ((cx + cy) & 1) ? 1.0 : -1.0;
					ancCb.at(cx, cy) += kCheckerCb * s;
					ancCr.at(cx, cy) -= kCheckerCr * s;
					const double mBand = kPerturbAmp * std::sin(2.0 * kPi * cx / 6.0) * std::cos(2.0 * kPi * cy / 7.0);
					ancPertCb.at(cx, cy) = ancCb.at(cx, cy) + mBand;
				}
			}

			OwnedTex tCur(ctx.gpu), tPrev(ctx.gpu), tNext(ctx.gpu), tAnc(ctx.gpu), tAncPert(ctx.gpu);
			OwnedTex tDelta(ctx.gpu), tDeliv(ctx.gpu), tLumaW(ctx.gpu), tLumaD(ctx.gpu);
			Assert::IsTrue(UploadUvPair(ctx.gpu, tCur.tex, fx.curCb, fx.curCr));
			Assert::IsTrue(UploadUvPair(ctx.gpu, tPrev.tex, fx.prevCb, fx.prevCr));
			Assert::IsTrue(UploadUvPair(ctx.gpu, tNext.tex, fx.nextCb, fx.nextCr));
			Assert::IsTrue(UploadUvPair(ctx.gpu, tAnc.tex, ancCb, ancCr));
			Assert::IsTrue(UploadUvPair(ctx.gpu, tAncPert.tex, ancPertCb, ancCr));
			Assert::IsTrue(EnsureChromaOutputs(ctx.gpu, tDelta, tDeliv, fx.cW, fx.cH));
			const LumaExports lx = MakeLumaExports(fx.cw, fx.ch, 3);
			Assert::IsTrue(UploadCellArrTex(ctx.gpu, tLumaW.tex, lx.weights, fx.cw, fx.ch));
			Assert::IsTrue(UploadCellArrTex(ctx.gpu, tLumaD.tex, lx.diagC, fx.cw, fx.ch));

			struct ReuseMode
			{
				const char* name;
				bool reuse;
				bool lean;
			};
			const ReuseMode modes[3] = { { "reuseOff", false, false }, { "nonLeanReuse", true, false }, { "leanReuse", true, true } };

			for (int mi = 0; mi < 3; ++mi)
			{
				const ReuseMode& md = modes[mi];
				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;
				cfg.enableA2eEmpiricalPrior = false;
				cfg.enableAnchoredCarry = true;
				cfg.enableDpbDetailBankV2 = true;
				cfg.enableDpbKalmanAccum = false;
				cfg.enableDpbAgreementVoter = false;
				cfg.enableDpbNeighborhoodEnvelopeClamp = false;
				cfg.chromaReuseLumaWeights = md.reuse;
				cfg.enableLeanChromaLumaReuse = md.lean;

				const PlaneStats st = StatsOf({ &fx.curCb, &fx.curCr, &fx.prevCb, &fx.prevCr, &fx.nextCb, &fx.nextCr, &ancCb, &ancCr });
				const double bound = DerivedChromaFp32ParityBound(3, st, PooledCellSamples(cfg, fx.subX, fx.subY));

				// ---- CPU oracle: seed the 4:4:4 anchor canvas, then the K = 3 frame (prev, next, canvas anchor). ----
				TdV2ChromaEngine cpu(cfg);
				ChromaProcessInput cSeed = MakeCpuInput(fx, 100u, ancCb, ancCr);
				cSeed.isAnchorFrame = true;
				cSeed.enableCarriedCfl = false;
				(void)cpu.ProcessFrame(cSeed, nullptr);

				ChromaProcessInput cIn = MakeCpuInput(fx, 101u, fx.curCb, fx.curCr);
				cIn.prevPeak = { &fx.prevCb, &fx.prevCr, &fx.prevMf, false };
				cIn.nextPeak = { &fx.nextCb, &fx.nextCr, &fx.nextMf, false };
				cIn.enableAnchorCanvasRef = true;
				cIn.enableCarriedCfl = false;
				cIn.hasAnchorReadMotion = true;
				cIn.anchorReadMotion = fx.zeroMf;
				if (md.reuse)
				{
					cIn.lumaCellWeights = &lx.weights;
					cIn.lumaRefRoles = lx.roles;
					cIn.lumaActiveRefCount = lx.activeCount;
				}
				if (md.lean)
					cIn.lumaCellDiagC = &lx.diagC;
				const ChromaProcessResult cRes = cpu.ProcessFrame(cIn, nullptr);
				Assert::AreEqual(static_cast<size_t>(3), cRes.activeRefCount, L"CPU K=3 must use prev, next and the anchor canvas");
				Assert::IsTrue(cRes.anchorCanvasUsed, L"CPU K=3 must read the 4:4:4 anchor canvas (slot 2)");

				// ---- GPU: seed the coded-grid anchor bank from `seedTex`, then the K = 3 frame. ----
				auto runGpu = [&](pl_tex seedTex, TdV2Plane& outCb, TdV2Plane& outCr, ChromaGpuOutput& outInfo)
				{
					ChromaGuard g(ctx.gpu, cfg);
					ChromaGpuInput gSeed = MakeGpuInput(fx, 100u, seedTex);
					gSeed.isAnchorFrame = true;
					ChromaGpuOutput gSeedOut{};
					gSeedOut.outCodedDeltaTex = tDelta.tex;
					gSeedOut.outDeliveredUvTex = tDeliv.tex;
					Assert::IsTrue(g.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gSeed, gSeedOut, nullptr, nullptr), L"GPU anchor seed failed");
					Assert::IsTrue(g.engine.HasChromaAnchor(), L"GPU anchor bank must be seeded");

					ChromaGpuInput gIn = MakeGpuInput(fx, 101u, tCur.tex);
					gIn.prevPeak.cleanUvTex = tPrev.tex;
					gIn.prevPeak.lumaMotion = &fx.prevMf;
					gIn.nextPeak.cleanUvTex = tNext.tex;
					gIn.nextPeak.lumaMotion = &fx.nextMf;
					gIn.hasAnchorMotion = true;
					gIn.anchorLumaMotion = &fx.zeroMf;
					if (md.reuse)
					{
						gIn.lumaCellWeightsTex = tLumaW.tex;
						gIn.lumaRefRoles = lx.roles;
						gIn.lumaActiveRefCount = lx.activeCount;
					}
					if (md.lean)
						gIn.lumaCellDiagCTex = tLumaD.tex;
					outInfo = ChromaGpuOutput{};
					outInfo.outCodedDeltaTex = tDelta.tex;
					outInfo.outDeliveredUvTex = tDeliv.tex;
					outInfo.readbackCellDiagnostics = true;
					Assert::IsTrue(g.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gIn, outInfo, nullptr, nullptr), L"GPU K=3 frame failed");
					Assert::IsTrue(DownloadDeliveredUv(ctx.gpu, tDeliv.tex, fx.cW, fx.cH, outCb, outCr));
				};

				TdV2Plane gCb, gCr;
				ChromaGpuOutput gInfo{};
				runGpu(tAnc.tex, gCb, gCr, gInfo);
				Assert::IsTrue(gInfo.succeeded);
				Assert::AreEqual(static_cast<size_t>(3), gInfo.activeRefCount, L"GPU K=3 must engage the anchor slot (TD_REF_K = 3)");
				Assert::AreEqual(md.lean, gInfo.usedLeanLumaReuse, L"GPU lean engagement must follow the mode");

				const double dCb = MaxAbsDiff(gCb, cRes.outputCb);
				const double dCr = MaxAbsDiff(gCr, cRes.outputCr);
				Assert::IsTrue(dCb <= bound && dCr <= bound,
					(Msg("K=3 mode %.0f |GPU-CPU| Cb=%.6f Cr=%.6f > derived FP32 bound %.6f", mi, dCb, dCr, bound)).c_str());

				// Negative control: perturbed GPU anchor bank (slot 2 input) vs the clean CPU canvas must break the bar.
				TdV2Plane pCb, pCr;
				ChromaGpuOutput pInfo{};
				runGpu(tAncPert.tex, pCb, pCr, pInfo);
				Assert::AreEqual(static_cast<size_t>(3), pInfo.activeRefCount);
				const double pdCb = MaxAbsDiff(pCb, cRes.outputCb);
				Assert::IsTrue(pdCb > bound,
					(Msg("Negative control mode %.0f: perturbed slot-2 anchor |GPU-CPU| Cb=%.6f must exceed %.6f", mi, pdCb, bound)).c_str());
			}
			ctx.AssertCleanLog("K3ChromaAnchorSlotParityAgainstCpuCanvasAcrossReuseModes");
		}

		// =========================================================================================================
		// 2. Chroma norm16 (SC-06: RG16 L, RGBA16 MH/bandTmp) picture parity, 4:2:0 and 4:2:2, half-L (SC-07) on/off,
		//    lean reuse (SC-12) on/off, Preset::RealTime, sourceBits 10.
		//    Oracles: (i) the same GPU path with enableNorm16RealTimeBands = false (FP32 storage) at
		//    storageBound + fp32Bound (fp32Bound covers the pack/unpack FP32 arithmetic); (ii) the untouched CPU engine
		//    at fp32Bound + storageBound when half-L is off. The CPU chroma engine has no SC-07 half-res L
		//    (TdV2Chroma.cpp has no enableHalfResChromaL), so for half-L on only oracle (i) exists.
		//    Precondition asserted separately: GPU FP32 vs CPU within fp32Bound (RealTime chroma CPU parity had no test
		//    before; a red there is a RealTime FP32 divergence, not a norm16 one).
		//    Engagement: usedNorm16ChromaL && usedNorm16ChromaMH on norm16 runs, both false on FP32 runs,
		//    usedHalfResChromaL == halfL, usedLeanLumaReuse == lean.
		//    Old form: only the usedNorm16ChromaMH flag was asserted (TdV2Pass3RedTeamTests.cpp:1588-1594), no picture.
		//    Mutants caught: wrong l-map/s-map pairing in td_ch_pack_mh / td_ch_unpack_mh, wrong zero point (10923 / 32767),
		//    missing TD_CH_MH_NORM16 unpack on one reader (a 0.25 * peak or 0.5 * peak offset).
		//    Negative control: the prev reference Cb shifted by c = 10 x (storageBound + fp32Bound); a constant shift moves
		//    the stored prev L band by exactly c (M, H unchanged), the same as a stored-band error of c; with every L
		//    weight >= 0.16 (lean/reuse exports) or the solved weights, the output must leave the bar.
		// =========================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaNorm16BandStorageParityAcross420And422HalfLAndLean)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaNorm16BandStorageParityAcross420And422HalfLAndLean)
		{
			using namespace TdV2P6OracleNs;
			WarpCtx ctx;
			ctx.AssertReady();
			const int lumaW = 64;
			const int lumaH = 64;
			const int sourceBits = 10;
			const DeliveredChromaFormat fmts[2] = { DeliveredChromaFormat::Yuv420, DeliveredChromaFormat::Yuv422 };

			for (int fi = 0; fi < 2; ++fi)
			{
				const UvFixture fx = BuildPanFixture(lumaW, lumaH, fmts[fi], SitingSpec::Left(), 1.0, 1.0, 32000u + 10u * fi);
				OwnedTex tCur(ctx.gpu), tPrev(ctx.gpu), tNext(ctx.gpu), tPrevPert(ctx.gpu);
				OwnedTex tDelta(ctx.gpu), tDeliv(ctx.gpu), tLumaW(ctx.gpu), tLumaD(ctx.gpu);
				Assert::IsTrue(UploadUvPair(ctx.gpu, tCur.tex, fx.curCb, fx.curCr));
				Assert::IsTrue(UploadUvPair(ctx.gpu, tPrev.tex, fx.prevCb, fx.prevCr));
				Assert::IsTrue(UploadUvPair(ctx.gpu, tNext.tex, fx.nextCb, fx.nextCr));
				Assert::IsTrue(EnsureChromaOutputs(ctx.gpu, tDelta, tDeliv, fx.cW, fx.cH));
				const LumaExports lx = MakeLumaExports(fx.cw, fx.ch, 2);
				Assert::IsTrue(UploadCellArrTex(ctx.gpu, tLumaW.tex, lx.weights, fx.cw, fx.ch));
				Assert::IsTrue(UploadCellArrTex(ctx.gpu, tLumaD.tex, lx.diagC, fx.cw, fx.ch));
				const PlaneStats st = StatsOf({ &fx.curCb, &fx.curCr, &fx.prevCb, &fx.prevCr, &fx.nextCb, &fx.nextCr });

				for (int hl = 0; hl < 2; ++hl)
				{
					for (int ln = 0; ln < 2; ++ln)
					{
						const bool halfL = (hl == 1);
						const bool lean = (ln == 1);
						Config cfgN16 = MakePreset(Preset::RealTime, Mode::On);
						cfgN16.sourceBits = sourceBits;
						cfgN16.enableLongAnchor = false;
						cfgN16.enableCarryForward = false;
						cfgN16.enableA2eEmpiricalPrior = false;
						cfgN16.enableHalfResChromaL = halfL;
						cfgN16.chromaReuseLumaWeights = lean;
						cfgN16.enableLeanChromaLumaReuse = lean;
						cfgN16.enableNorm16RealTimeBands = true;
						Config cfgF32 = cfgN16;
						cfgF32.enableNorm16RealTimeBands = false;
						Assert::IsTrue(ShouldUseNorm16Bands(cfgN16) && !ShouldUseNorm16Bands(cfgF32));

						const double storage = DerivedChromaNorm16StorageBound(sourceBits, halfL);
						const double fp = DerivedChromaFp32ParityBound(2, st, PooledCellSamples(cfgN16, fx.subX, fx.subY));
						const double combo = static_cast<double>(fi * 4 + hl * 2 + ln);

						auto runGpu = [&](const Config& cfg, pl_tex prevTex, TdV2Plane& outCb, TdV2Plane& outCr, ChromaGpuOutput& info)
						{
							ChromaGuard g(ctx.gpu, cfg);
							ChromaGpuInput gIn = MakeGpuInput(fx, 200u, tCur.tex);
							gIn.prevPeak.cleanUvTex = prevTex;
							gIn.prevPeak.lumaMotion = &fx.prevMf;
							gIn.nextPeak.cleanUvTex = tNext.tex;
							gIn.nextPeak.lumaMotion = &fx.nextMf;
							if (lean)
							{
								gIn.lumaCellWeightsTex = tLumaW.tex;
								gIn.lumaCellDiagCTex = tLumaD.tex;
								gIn.lumaRefRoles = lx.roles;
								gIn.lumaActiveRefCount = lx.activeCount;
							}
							info = ChromaGpuOutput{};
							info.outCodedDeltaTex = tDelta.tex;
							info.outDeliveredUvTex = tDeliv.tex;
							info.readbackCellDiagnostics = true;
							Assert::IsTrue(g.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gIn, info, nullptr, nullptr), L"GPU RealTime chroma failed");
							Assert::IsTrue(DownloadDeliveredUv(ctx.gpu, tDeliv.tex, fx.cW, fx.cH, outCb, outCr));
						};

						TdV2Plane n16Cb, n16Cr, f32Cb, f32Cr;
						ChromaGpuOutput n16Info{}, f32Info{};
						runGpu(cfgN16, tPrev.tex, n16Cb, n16Cr, n16Info);
						runGpu(cfgF32, tPrev.tex, f32Cb, f32Cr, f32Info);
						Assert::IsTrue(n16Info.usedNorm16ChromaL && n16Info.usedNorm16ChromaMH,
							(Msg("combo %.0f: norm16 run must store L in RG16 and MH in RGBA16", combo)).c_str());
						Assert::IsFalse(f32Info.usedNorm16ChromaL || f32Info.usedNorm16ChromaMH,
							(Msg("combo %.0f: FP32 oracle run must not use norm16 storage", combo)).c_str());
						Assert::AreEqual(halfL, n16Info.usedHalfResChromaL, L"half-res chroma L engagement must follow SC-07");
						Assert::AreEqual(halfL, f32Info.usedHalfResChromaL, L"FP32 oracle half-L must match the norm16 run");
						Assert::AreEqual(lean, n16Info.usedLeanLumaReuse, L"lean engagement must follow SC-12");
						Assert::AreEqual(lean, f32Info.usedLeanLumaReuse, L"FP32 oracle lean must match the norm16 run");

						// Non-vacuity: TD moved the picture by far more than the bar, so parity is not trivially met.
						const double moved = (std::max)(MaxAbsDiff(n16Cb, fx.curCb), MaxAbsDiff(n16Cr, fx.curCr));
						Assert::IsTrue(moved > 4.0 * (storage + fp),
							(Msg("combo %.0f: norm16 TD delta %.4f too small to test a %.4f bar", combo, moved, storage + fp)).c_str());

						const double dGG = (std::max)(MaxAbsDiff(n16Cb, f32Cb), MaxAbsDiff(n16Cr, f32Cr));
						Assert::IsTrue(dGG <= storage + fp,
							(Msg("combo %.0f: |GPU norm16 - GPU FP32| = %.5f > derived %.5f", combo, dGG, storage + fp)).c_str());

						TdV2Plane oracleCb = f32Cb;
						if (!halfL)
						{
							TdV2ChromaEngine cpu(cfgN16);
							ChromaProcessInput cIn = MakeCpuInput(fx, 200u, fx.curCb, fx.curCr);
							cIn.prevPeak = { &fx.prevCb, &fx.prevCr, &fx.prevMf, false };
							cIn.nextPeak = { &fx.nextCb, &fx.nextCr, &fx.nextMf, false };
							if (lean)
							{
								cIn.lumaCellWeights = &lx.weights;
								cIn.lumaCellDiagC = &lx.diagC;
								cIn.lumaRefRoles = lx.roles;
								cIn.lumaActiveRefCount = lx.activeCount;
							}
							const ChromaProcessResult cRes = cpu.ProcessFrame(cIn, nullptr);
							Assert::AreEqual(static_cast<size_t>(2), cRes.activeRefCount);
							const double dPre = (std::max)(MaxAbsDiff(f32Cb, cRes.outputCb), MaxAbsDiff(f32Cr, cRes.outputCr));
							Assert::IsTrue(dPre <= fp,
								(Msg("combo %.0f precondition: RealTime GPU FP32 vs CPU = %.6f > %.6f", combo, dPre, fp)).c_str());
							const double dCpu = (std::max)(MaxAbsDiff(n16Cb, cRes.outputCb), MaxAbsDiff(n16Cr, cRes.outputCr));
							Assert::IsTrue(dCpu <= storage + fp,
								(Msg("combo %.0f: |GPU norm16 - CPU| = %.5f > derived %.5f", combo, dCpu, storage + fp)).c_str());
							oracleCb = cRes.outputCb;
						}

						// Negative control: a prev-reference band error of c = 10 x bar must leave the bar.
						const double shift = 10.0 * (storage + fp);
						TdV2Plane prevPertCb = fx.prevCb;
						for (double& v : prevPertCb.v)
							v += shift;
						Assert::IsTrue(UploadUvPair(ctx.gpu, tPrevPert.tex, prevPertCb, fx.prevCr));
						TdV2Plane pCb, pCr;
						ChromaGpuOutput pInfo{};
						runGpu(cfgN16, tPrevPert.tex, pCb, pCr, pInfo);
						const double dNeg = MaxAbsDiff(pCb, oracleCb);
						Assert::IsTrue(dNeg > storage + fp,
							(Msg("combo %.0f negative control: shifted prev band moved output only %.5f <= %.5f", combo, dNeg, storage + fp)).c_str());
					}
				}
			}
			ctx.AssertCleanLog("ChromaNorm16BandStorageParityAcross420And422HalfLAndLean");
		}

		// =========================================================================================================
		// 3. Guard-counter semantics (OD-10): guardViolationCells counts UNIQUE luma-grid cells where Cb OR Cr violated
		//    (CPU since 265b1daef, TdV2Chroma.cpp:4384-4389; GPU TdV2ChromaGpu.cpp:7243-7247 from per-cell Cb/Cr guard flags).
		//    Independent oracle: the violating cells are placed by construction. Per channel, a chosen cell carries
		//    leaked + coded grain in the clean plane (sigma 5 + 5) and own grain in received (sigma 3) with
		//    retainedGrainVar 25 against smooth zero-motion references; every other cell has received == clean == the
		//    references and retainedGrainVar 0, which the guard skips by construction (ownGrainE <= floor and retained <=
		//    floor, :4362). Guard target: in = (9 + 25 + 25) gF and (sqrt(9) + sqrt(25))^2 gF = 64 gF >= in, so the
		//    target equals in and ANY repair removing more than 1 - sqrt((0.9604 * 59 - 9) / 50) ~ 2.4 % of the clean
		//    H amplitude violates (TdGuardPort kMinVarianceRetention 0.9604). explicitFocusChangeCells = all-zero disables
		//    the cross-channel stand-in focus veto, so each channel's cells are independent.
		//    Cb set A (5 cells), Cr set B (4 cells), overlap 2 -> |A u B| = 7 < |A| + |B| = 9.
		//    Per-channel sets are measured through the engines with single-channel fixtures (count == |A|, == |B|), the
		//    union with the joint fixture; the test does the set arithmetic itself.
		//    Old form / mutant: the pre-265b1daef CPU `++res.guardViolationCells` per channel gives 9 on the joint fixture.
		//    Negative control: the per-channel sum of the production single-channel counts (the old semantic) must NOT
		//    equal either engine's joint count.
		//    Bar: integer equality (exact counters).
		// =========================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaGuardCounterEqualsUniqueCbCrCellUnionOnCpuAndGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaGuardCounterEqualsUniqueCbCrCellUnionOnCpuAndGpu)
		{
			using namespace TdV2P6OracleNs;
			WarpCtx ctx;
			ctx.AssertReady();
			const int lumaW = 96;
			const int lumaH = 96;
			const int cellPx = kCanonicalBlockPx;
			const int cw = lumaW / cellPx;
			const int ch = lumaH / cellPx;
			const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);

			std::vector<uint8_t> setA(nCells, 0u), setB(nCells, 0u);
			const int aCells[5][2] = { { 1, 1 }, { 2, 1 }, { 3, 1 }, { 1, 4 }, { 2, 4 } };
			const int bCells[4][2] = { { 3, 1 }, { 4, 1 }, { 2, 4 }, { 4, 3 } };
			for (const auto& c : aCells)
				setA[static_cast<size_t>(c[1] * cw + c[0])] = 1u;
			for (const auto& c : bCells)
				setB[static_cast<size_t>(c[1] * cw + c[0])] = 1u;
			size_t sizeA = 0, sizeB = 0, sizeUnion = 0;
			for (size_t i = 0; i < nCells; ++i)
			{
				sizeA += static_cast<size_t>(setA[i]);
				sizeB += static_cast<size_t>(setB[i]);
				sizeUnion += static_cast<size_t>(setA[i] | setB[i]);
			}
			Assert::AreEqual(static_cast<size_t>(5), sizeA);
			Assert::AreEqual(static_cast<size_t>(4), sizeB);
			Assert::AreEqual(static_cast<size_t>(7), sizeUnion);
			Assert::IsTrue(sizeUnion < sizeA + sizeB, L"fixture must overlap so union and per-channel sum differ");

			TdV2Plane smoothCb(lumaW, lumaH, 0.0), smoothCr(lumaW, lumaH, 0.0);
			for (int y = 0; y < lumaH; ++y)
			{
				for (int x = 0; x < lumaW; ++x)
				{
					smoothCb.at(x, y) = 500.0 + 0.35 * x + 0.25 * y;
					smoothCr.at(x, y) = 520.0 - 0.30 * x + 0.20 * y;
				}
			}
			const CellMotionField zeroMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
			const std::vector<uint8_t> noFocusChange(nCells, 0u);

			auto grainify = [&](const TdV2Plane& base, const std::vector<uint8_t>& set, uint32_t seed,
			                    TdV2Plane& clean, TdV2Plane& rec, std::vector<double>& retained)
			{
				clean = base;
				rec = base;
				retained.assign(nCells, 0.0);
				std::mt19937 rng(seed);
				std::normal_distribution<double> leak(0.0, 5.0);
				std::normal_distribution<double> code(0.0, 5.0);
				std::normal_distribution<double> own(0.0, 3.0);
				for (int y = 0; y < lumaH; ++y)
				{
					for (int x = 0; x < lumaW; ++x)
					{
						const size_t ci = static_cast<size_t>((y / cellPx) * cw + (x / cellPx));
						if (set[ci] == 0u)
							continue;
						clean.at(x, y) = base.at(x, y) + leak(rng) + code(rng);
						rec.at(x, y) = clean.at(x, y) + own(rng);
					}
				}
				for (size_t ci = 0; ci < nCells; ++ci)
					retained[ci] = set[ci] != 0u ? 25.0 : 0.0;
			};

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = false;
			cfg.enableA2eEmpiricalPrior = false;
			cfg.enableSmoothLayer4Guard = false;
			cfg.chromaReuseLumaWeights = false;

			const std::vector<uint8_t> none(nCells, 0u);
			auto runBoth = [&](const std::vector<uint8_t>& cbSet, const std::vector<uint8_t>& crSet, uint64_t seq,
			                   size_t& cpuCount, size_t& gpuCount)
			{
				ChromaProcessInput in{};
				in.seq = seq;
				in.deliveredFormat = DeliveredChromaFormat::Yuv444;
				in.codedSubsampling = ChromaSubsampling::Yuv444;
				in.siting = SitingSpec::Left();
				in.lumaW = lumaW;
				in.lumaH = lumaH;
				in.activeRect = ActiveRect::Full(lumaW, lumaH);
				grainify(smoothCb, cbSet, 33100u, in.cleanCb, in.receivedCb, in.retainedGrainVarCb);
				grainify(smoothCr, crSet, 33200u, in.cleanCr, in.receivedCr, in.retainedGrainVarCr);
				in.hasCleanSplit = true;
				in.prevPeak = { &smoothCb, &smoothCr, &zeroMf, false };
				in.nextPeak = { &smoothCb, &smoothCr, &zeroMf, false };
				in.hasStepPrior = true;
				in.estimatedStepDelta = 24.0;
				in.explicitFocusChangeCells = &noFocusChange;

				TdV2ChromaEngine cpu(cfg);
				const ChromaProcessResult cRes = cpu.ProcessFrame(in, nullptr);
				ChromaGuard g(ctx.gpu, cfg);
				const ChromaGpuProcessResult gRes = g.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
				Assert::IsTrue(gRes.succeeded, L"GPU ProcessChromaPlanes failed");
				Assert::AreEqual(static_cast<size_t>(2), cRes.activeRefCount);
				Assert::AreEqual(static_cast<size_t>(2), gRes.activeRefCount);
				cpuCount = cRes.guardViolationCells;
				gpuCount = gRes.guardViolationCells;
			};

			size_t cpuA = 0, gpuA = 0, cpuB = 0, gpuB = 0, cpuAB = 0, gpuAB = 0;
			runBoth(setA, none, 3301u, cpuA, gpuA);
			runBoth(none, setB, 3302u, cpuB, gpuB);
			runBoth(setA, setB, 3303u, cpuAB, gpuAB);

			// Construction check through the engines: each channel's violating cells are exactly its constructed set.
			Assert::AreEqual(sizeA, cpuA, L"CPU Cb-only fixture must violate exactly the |A| constructed cells");
			Assert::AreEqual(sizeA, gpuA, L"GPU Cb-only fixture must violate exactly the |A| constructed cells");
			Assert::AreEqual(sizeB, cpuB, L"CPU Cr-only fixture must violate exactly the |B| constructed cells");
			Assert::AreEqual(sizeB, gpuB, L"GPU Cr-only fixture must violate exactly the |B| constructed cells");

			// Unique-cell semantic: CPU == GPU == |A u B|.
			Assert::AreEqual(sizeUnion, cpuAB, L"CPU guardViolationCells must equal |A u B| (unique luma-grid cells)");
			Assert::AreEqual(sizeUnion, gpuAB, L"GPU guardViolationCells must equal |A u B| (unique luma-grid cells)");
			Assert::AreEqual(cpuAB, gpuAB, L"CPU and GPU guard counters must agree");

			// Negative control: the old per-channel semantic (sum of production single-channel counts) fails the equality.
			const size_t perChannelSum = cpuA + cpuB;
			Assert::AreEqual(sizeA + sizeB, perChannelSum);
			Assert::AreNotEqual(perChannelSum, cpuAB, L"Negative control: per-channel sum must not equal the unique-cell count");
			Assert::AreNotEqual(perChannelSum, gpuAB, L"Negative control: per-channel sum must not equal the GPU count");
			ctx.AssertCleanLog("ChromaGuardCounterEqualsUniqueCbCrCellUnionOnCpuAndGpu");
		}

		// =========================================================================================================
		// 4. C3 per-corner Huber (the reformulated knee `knee * max(q, floor)` vs diffSq with k * inv(diffSq),
		//    TdV2ChromaGpu.cpp:3156-3174, audit-td-grain #2(b)) against the untouched CPU oracle on textured content whose
		//    coded-damage amplitude is log-spread over 0.25x .. 16x per cell, so residuals cover both sides of the knee
		//    in many cells. Continuity argument: the taper factor k / diffSq equals 1 at diffSq = k, so a comparison that
		//    rounds the other way at the knee changes the weight by <= |1 - k / diffSq| <= a few u, inside the FP32 bar.
		//    Engagement: CPU Huber ON vs CPU Huber OFF must differ by more than the bar (the knee is active).
		//    Bar: DerivedChromaFp32ParityBound(K = 2) on this fixture's value range.
		//    Mutants caught: knee scaled or squared differently on the GPU, taper applied below the knee, or dropped.
		//    Negative control: GPU Huber ON vs CPU Huber OFF (a knee-dropped oracle) must exceed the bar.
		//    Not covered (would need a per-cell q readback): residuals placed within a few ULP of each cell's knee.
		// =========================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaPerCornerHuberEngagedParityAcrossKneeSpanningResiduals)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaPerCornerHuberEngagedParityAcrossKneeSpanningResiduals)
		{
			using namespace TdV2P6OracleNs;
			WarpCtx ctx;
			ctx.AssertReady();
			const int lumaW = 96;
			const int lumaH = 96;
			const UvFixture fx = BuildPanFixture(lumaW, lumaH, DeliveredChromaFormat::Yuv420, SitingSpec::TopLeftType2(), 0.25, 16.0, 34000u);
			const PlaneStats st = StatsOf({ &fx.curCb, &fx.curCr, &fx.prevCb, &fx.prevCr, &fx.nextCb, &fx.nextCr });

			TdV2Plane outCpu[2][2];
			TdV2Plane outGpu[2][2];
			double bound = 0.0;
			for (int hu = 0; hu < 2; ++hu)
			{
				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;
				cfg.enableA2eEmpiricalPrior = false;
				cfg.chromaReuseLumaWeights = false;
				cfg.enablePerCornerHuber = (hu == 1);
				bound = DerivedChromaFp32ParityBound(2, st, PooledCellSamples(cfg, fx.subX, fx.subY));

				ChromaProcessInput in = MakeCpuInput(fx, 400u + static_cast<uint64_t>(hu), fx.curCb, fx.curCr);
				in.prevPeak = { &fx.prevCb, &fx.prevCr, &fx.prevMf, false };
				in.nextPeak = { &fx.nextCb, &fx.nextCr, &fx.nextMf, false };

				TdV2ChromaEngine cpu(cfg);
				const ChromaProcessResult cRes = cpu.ProcessFrame(in, nullptr);
				ChromaGuard g(ctx.gpu, cfg);
				const ChromaGpuProcessResult gRes = g.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
				Assert::IsTrue(gRes.succeeded, L"GPU ProcessChromaPlanes failed");
				Assert::AreEqual(static_cast<size_t>(2), cRes.activeRefCount);
				Assert::AreEqual(static_cast<size_t>(2), gRes.activeRefCount);
				outCpu[hu][0] = cRes.outputCb;
				outCpu[hu][1] = cRes.outputCr;
				outGpu[hu][0] = gRes.outputCb;
				outGpu[hu][1] = gRes.outputCr;

				const double d = (std::max)(MaxAbsDiff(gRes.outputCb, cRes.outputCb), MaxAbsDiff(gRes.outputCr, cRes.outputCr));
				Assert::IsTrue(d <= bound,
					(Msg("Huber %.0f: |GPU-CPU| = %.6f > derived FP32 bound %.6f", hu, d, bound)).c_str());
			}

			const double engaged = (std::max)(MaxAbsDiff(outCpu[1][0], outCpu[0][0]), MaxAbsDiff(outCpu[1][1], outCpu[0][1]));
			Assert::IsTrue(engaged > bound,
				(Msg("Huber knee must be active on this fixture: CPU ON vs OFF = %.6f <= %.6f", engaged, bound)).c_str());

			const double neg = (std::max)(MaxAbsDiff(outGpu[1][0], outCpu[0][0]), MaxAbsDiff(outGpu[1][1], outCpu[0][1]));
			Assert::IsTrue(neg > bound,
				(Msg("Negative control: GPU Huber ON vs knee-dropped CPU = %.6f must exceed %.6f", neg, bound)).c_str());
			ctx.AssertCleanLog("ChromaPerCornerHuberEngagedParityAcrossKneeSpanningResiduals");
		}
	};
}
