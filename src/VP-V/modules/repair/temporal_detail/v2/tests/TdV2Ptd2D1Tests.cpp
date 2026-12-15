// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-TD2 D1 red tests (contract: P-TD specification, section "P-TD2", item D1).
// BUILDS ONLY AFTER BLUE D1 LANDS: it reads the new counter anchorHeldOutVetoCells on ChromaProcessResult (CPU) and on
// ChromaGpuOutput (GPU; the K = 3 anchor path is reachable only through ProcessChromaGpu, whose output struct the
// ChromaGpuProcessResult wrapper copies field by field).
//
// D1: the GPU chroma engine must apply the CPU CHR-HIGH-4 anchor held-out veto (TdV2Chroma.cpp, after the anchor canvas
// motion gate): per luma cell, Cb only, on the anchor ref,
//   (mid)  both mid-band variances > 2 gains.mid q and NCC(cur M, anchor M) < nccMin = min(0.5, sqrt(kHuberKneeSq) /
//          sqrt(EffectiveSamplesForBand(1, n)))  -> veto;
//   (mean) |mean(anchor L) - mean(cur L)| > kappa sqrt(max(A2 totalVar stepScale^2, q) gains.low) -> veto;
// a vetoed cell gets gateL = gateMH = gateH = 0 for the anchor ref. q = DepthScale^2 / 12.
// Oracle: the untouched CPU engine (outputs at the OD-26 derived K = 3 bound) AND an expected veto set computed in this
// test from the formula above on the fixture's planes (production DecomposeActiveBands, the same band split the engines
// use). The fixture is built so every cell's statistic is far from its threshold (asserted: vetoed cells >= 1.25 x the
// threshold, kept cells <= 0.8 x; NCC at least 0.1 from nccMin), so FP32 vs FP64 cannot flip a decision.
// Per-cell gate equality: no per-cell gate readback exists (question to the lead); it is shown by equal counters, equal
// expected sets and per-cell output parity within the bound (a missed veto blends an anchor whose M band is -M_cur or
// whose L mean is >= 1.25 x the limit off, far above the bound; see the negative control).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include "TdV2ChromaFp32ParityBound.h"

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
namespace TdV2Ptd2D1Ns
{
	using namespace TdV2;
	using namespace TdV2::Gpu;
	using namespace TdV2ChromaParity;

	constexpr double kPi = 3.14159265358979323846;
	// Decision margins of the fixture (see header): far beyond FP32 relative error (~1e-6) and the 1:1 canvas sampling.
	constexpr double kVetoMargin = 1.25;
	constexpr double kKeepMargin = 0.8;
	constexpr double kNccMargin = 0.1;

	static std::wstring Msg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		Logger::WriteMessage(buf);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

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

		explicit OwnedTex(pl_gpu g)
			: gpu(g)
		{
		}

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

		ChromaGuard(pl_gpu g, const Config& cfg)
			: gpu(g), engine(cfg)
		{
		}

		~ChromaGuard()
		{
			engine.Release(gpu);
		}

		ChromaGuard(const ChromaGuard&) = delete;
		ChromaGuard& operator=(const ChromaGuard&) = delete;
	};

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

	static bool UploadUvPair(pl_gpu gpu, pl_tex& tex, const TdV2Plane& cb, const TdV2Plane& cr)
	{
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

	// Test-constructed luma exports for the lean mode (inputs, identical for CPU and GPU): per band the K = 3 weights sum
	// to 1.2 (0.40 - 0.08 b) < 1; diagC 2.6 .. 7.8 codes^2 (P6 tests writer's construction).
	static void MakeLumaExports(int cw, int ch, CellArr& weights, CellArr& diagC)
	{
		const size_t n = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		for (int b = 0; b < 3; ++b)
		{
			for (int k = 0; k < kMaxBlendRefs; ++k)
			{
				weights[b][k].assign(n, 0.0);
				diagC[b][k].assign(n, 0.0);
				if (k >= 3)
					continue;
				for (size_t ci = 0; ci < n; ++ci)
				{
					const double phase = static_cast<double>(ci) + static_cast<double>(k);
					weights[b][k][ci] = (0.40 - 0.08 * b) / 3.0 * (1.0 + 0.2 * std::sin(0.7 * phase));
					diagC[b][k][ci] = (6.0 - 1.5 * b) * (1.0 + 0.3 * std::cos(0.5 * phase));
				}
			}
		}
	}

	// Same 3*cw x ch RGBA32F layout as the ProcessChromaPlanes lumaCellWeights upload (.xyz = slots 0..2).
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

	// ---- Fixture: panning textured chroma (TdV2GpuWarpTests Part B scene), 4:2:0 TopLeftType2, 96 x 96 luma. ----
	struct D1Fixture
	{
		int lumaW = 96;
		int lumaH = 96;
		int cellPx = kCanonicalBlockPx;
		int cw = 0;
		int ch = 0;
		int cW = 0;
		int cH = 0;
		SitingSpec siting = SitingSpec::TopLeftType2();
		TdV2Plane curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		TdV2Plane ancMatchCb, ancMatchCr;
		CellMotionField prevMf, nextMf, zeroMf;
	};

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

	static TdV2Plane Dither(const TdV2Plane& base, uint32_t seed)
	{
		TdV2Plane out = base;
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> ud(-0.6, 0.6);
		for (double& v : out.v)
			v += ud(rng);
		return out;
	}

	static D1Fixture BuildFixture()
	{
		D1Fixture f;
		f.cw = f.lumaW / f.cellPx;
		f.ch = f.lumaH / f.cellPx;
		f.cW = f.lumaW / 2;
		f.cH = f.lumaH / 2;
		const double panX = 1.0;
		const double panY = -0.5;
		f.prevMf = CellMotionField::Uniform(f.cw, f.ch, -panX, -panY, -panX, -panY, RegionMotionClass::Camera);
		f.nextMf = CellMotionField::Uniform(f.cw, f.ch, +panX, +panY, +panX, +panY, RegionMotionClass::Camera);
		f.zeroMf = CellMotionField::Uniform(f.cw, f.ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
		f.curCb = TdV2Plane(f.cW, f.cH, 0.0);
		f.curCr = TdV2Plane(f.cW, f.cH, 0.0);
		TdV2Plane pCb(f.cW, f.cH, 0.0), pCr(f.cW, f.cH, 0.0), nCb(f.cW, f.cH, 0.0), nCr(f.cW, f.cH, 0.0);
		for (int cy = 0; cy < f.cH; ++cy)
		{
			const double ly = f.siting.CodedToLumaY(static_cast<double>(cy), 2);
			for (int cx = 0; cx < f.cW; ++cx)
			{
				const double lx = f.siting.CodedToLumaX(static_cast<double>(cx), 2);
				const double errCb = -4.5 * std::cos(2.0 * kPi * cy / 24.0) - 2.0 * std::cos(2.0 * kPi * cx / 3.5);
				const double errCr = +4.5 * std::sin(2.0 * kPi * cx / 24.0) + 2.0 * std::sin(2.0 * kPi * cy / 3.5);
				f.curCb.at(cx, cy) = SceneCb(lx - panX, ly - panY) + errCb;
				f.curCr.at(cx, cy) = SceneCr(lx - panX, ly - panY) + errCr;
				pCb.at(cx, cy) = SceneCb(lx, ly);
				pCr.at(cx, cy) = SceneCr(lx, ly);
				nCb.at(cx, cy) = SceneCb(lx - 2.0 * panX, ly - 2.0 * panY);
				nCr.at(cx, cy) = SceneCr(lx - 2.0 * panX, ly - 2.0 * panY);
			}
		}
		f.prevCb = Dither(pCb, 51001u);
		f.prevCr = Dither(pCr, 51002u);
		f.nextCb = Dither(nCb, 51003u);
		f.nextCr = Dither(nCr, 51004u);
		// Matching anchor (P6 construction): current clean + a Nyquist checkerboard. Its L band equals the current L band
		// (Gaussian response at Nyquist exp(-sigma^2 pi^2 / 2) < 1e-13 for sigma 2.5) and its M band differs by < 1.5 %
		// of the checker, so no cell is vetoed; the H-band checker keeps slot 2 contributing.
		f.ancMatchCb = f.curCb;
		f.ancMatchCr = f.curCr;
		for (int cy = 0; cy < f.cH; ++cy)
		{
			for (int cx = 0; cx < f.cW; ++cx)
			{
				const double s = ((cx + cy) & 1) ? 1.0 : -1.0;
				f.ancMatchCb.at(cx, cy) += 2.0 * s;
				f.ancMatchCr.at(cx, cy) -= 1.5 * s;
			}
		}
		return f;
	}

	// Coded rectangle of luma cell (cx, cy), the same bounds the CPU veto loop uses.
	static ActiveRect CellCodedRect(const D1Fixture& f, int cx, int cy)
	{
		const int x0 = (cx * f.cellPx) / 2;
		const int x1 = (std::min)(f.cW, ((cx + 1) * f.cellPx + 1) / 2);
		const int y0 = (cy * f.cellPx) / 2;
		const int y1 = (std::min)(f.cH, ((cy + 1) * f.cellPx + 1) / 2);
		return ActiveRect{ x0, y0, x1, y1 };
	}

	// Per-cell held-out statistics from the formula (test side), on production DecomposeActiveBands of the planes.
	struct VetoStats
	{
		std::vector<double> ncc;
		std::vector<double> nccMin;
		std::vector<uint8_t> midActive;
		std::vector<double> meanRatio;   // |mean(anchor L) - mean(cur L)| / limit
		std::vector<uint8_t> expectVeto;
	};

	static VetoStats ComputeVetoStats(const D1Fixture& f, const TdV2Plane& ancCb, const Config& cfg, const ChromaProcessInput& in)
	{
		const ActiveRect coded = ActiveRect::Full(f.cW, f.cH);
		const ThreeBandPlanes cur = DecomposeActiveBands(f.curCb, coded, nullptr);
		const ThreeBandPlanes anc = DecomposeActiveBands(ancCb, coded, nullptr);
		const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains();
		const double dScale = DepthScale(cfg.sourceBits);
		const double q = dScale * dScale / 12.0;
		const double midFloor = 2.0 * gains.mid * q;
		const double kappa = ClampPixelBoundKappa(cfg.pixelBoundKappa);
		const RoundingCellStats a2 = ComputeRoundingCellStats(in.estimatedStepDelta, in.deadZonePhi, in.zeroCoeffFraction);
		// cellStepScale is empty in this fixture, so the CPU uses stepScale 1 in every cell.
		const double limit = kappa * std::sqrt((std::max)(a2.totalVar, q) * gains.low);
		VetoStats vs;
		const size_t n = static_cast<size_t>(f.cw) * static_cast<size_t>(f.ch);
		vs.ncc.assign(n, 1.0);
		vs.nccMin.assign(n, 0.0);
		vs.midActive.assign(n, 0u);
		vs.meanRatio.assign(n, 0.0);
		vs.expectVeto.assign(n, 0u);
		for (int cy = 0; cy < f.ch; ++cy)
		{
			for (int cx = 0; cx < f.cw; ++cx)
			{
				const ActiveRect r = CellCodedRect(f, cx, cy);
				const size_t ci = static_cast<size_t>(cy) * static_cast<size_t>(f.cw) + static_cast<size_t>(cx);
				double sCM = 0.0, sAM = 0.0, sCL = 0.0, sAL = 0.0;
				double cnt = 0.0;
				for (int y = r.y0; y < r.y1; ++y)
				{
					for (int x = r.x0; x < r.x1; ++x)
					{
						sCM += cur.M.at(x, y);
						sAM += anc.M.at(x, y);
						sCL += cur.L.at(x, y);
						sAL += anc.L.at(x, y);
						cnt += 1.0;
					}
				}
				const double muC = sCM / cnt;
				const double muA = sAM / cnt;
				double vC = 0.0, vA = 0.0, cov = 0.0;
				for (int y = r.y0; y < r.y1; ++y)
				{
					for (int x = r.x0; x < r.x1; ++x)
					{
						const double dc = cur.M.at(x, y) - muC;
						const double da = anc.M.at(x, y) - muA;
						vC += dc * dc;
						vA += da * da;
						cov += dc * da;
					}
				}
				vC /= cnt;
				vA /= cnt;
				cov /= cnt;
				vs.midActive[ci] = (vC > midFloor && vA > midFloor) ? 1u : 0u;
				vs.ncc[ci] = cov / std::sqrt(vC * vA);
				vs.nccMin[ci] = (std::min)(0.5, std::sqrt(kHuberKneeSq) / std::sqrt(EffectiveSamplesForBand(1, cnt)));
				vs.meanRatio[ci] = std::fabs((sAL - sCL) / cnt) / limit;
				const bool midVeto = vs.midActive[ci] != 0u && vs.ncc[ci] < vs.nccMin[ci];
				vs.expectVeto[ci] = (midVeto || vs.meanRatio[ci] > 1.0) ? 1u : 0u;
				// Fixture margins (fail closed): no statistic near its threshold.
				Assert::IsTrue(vs.meanRatio[ci] >= kVetoMargin || vs.meanRatio[ci] <= kKeepMargin,
					Msg("D1 fixture: cell (%.0f,%.0f) mean ratio %.3f inside the [0.8, 1.25] decision margin", cx, cy, vs.meanRatio[ci]).c_str());
				Assert::IsTrue(vs.midActive[ci] == 0u || std::fabs(vs.ncc[ci] - vs.nccMin[ci]) >= kNccMargin,
					Msg("D1 fixture: cell (%.0f,%.0f) NCC %.3f within 0.1 of nccMin %.3f", cx, cy, vs.ncc[ci], vs.nccMin[ci]).c_str());
				const double vMin = (std::min)(vC, vA);
				Assert::IsTrue(vMin >= kVetoMargin * midFloor || vMin <= kKeepMargin * midFloor,
					Msg("D1 fixture: cell (%.0f,%.0f) mid variance %.4f near the floor %.4f", cx, cy, vMin, midFloor).c_str());
			}
		}
		return vs;
	}

	static size_t CountSet(const std::vector<uint8_t>& s)
	{
		size_t n = 0;
		for (uint8_t v : s)
			n += (v != 0u) ? 1u : 0u;
		return n;
	}

	static ChromaProcessInput MakeCpuInput(const D1Fixture& f, uint64_t seq, const TdV2Plane& cb, const TdV2Plane& cr)
	{
		ChromaProcessInput in{};
		in.seq = seq;
		in.deliveredFormat = DeliveredChromaFormat::Yuv420;
		in.codedSubsampling = ChromaSubsampling::Yuv420;
		in.siting = f.siting;
		in.lumaW = f.lumaW;
		in.lumaH = f.lumaH;
		in.activeRect = ActiveRect::Full(f.lumaW, f.lumaH);
		in.receivedCb = cb;
		in.receivedCr = cr;
		in.cleanCb = cb;
		in.cleanCr = cr;
		in.hasCleanSplit = true;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 40.0;
		return in;
	}

	static ChromaGpuInput MakeGpuInput(const D1Fixture& f, uint64_t seq, pl_tex cleanTex)
	{
		ChromaGpuInput in{};
		in.seq = seq;
		in.lumaW = f.lumaW;
		in.lumaH = f.lumaH;
		in.deliveredFormat = DeliveredChromaFormat::Yuv420;
		in.codedSubsampling = ChromaSubsampling::Yuv420;
		in.siting = f.siting;
		in.activeRect = ActiveRect::Full(f.lumaW, f.lumaH);
		in.receivedTex = cleanTex;
		in.cleanUvTex = cleanTex;
		in.hasCleanSplit = true;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 40.0;
		return in;
	}

	static Config K3Config(bool lean)
	{
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.enableLongAnchor = false;
		cfg.enableCarryForward = false;
		cfg.enableA2eEmpiricalPrior = false;
		cfg.enableAnchoredCarry = true;
		cfg.enableDpbDetailBankV2 = true;
		cfg.enableDpbKalmanAccum = false;
		cfg.enableDpbAgreementVoter = false;
		cfg.enableDpbNeighborhoodEnvelopeClamp = false;
		cfg.chromaReuseLumaWeights = lean;
		cfg.enableLeanChromaLumaReuse = lean;
		return cfg;
	}

	struct K3Run
	{
		ChromaProcessResult cpu;
		ChromaGpuOutput gpuInfo;
		TdV2Plane gpuCb;
		TdV2Plane gpuCr;
	};

	// Seeds the CPU 4:4:4 anchor canvas and the GPU coded-grid anchor bank from (seedCb, seedCr) (the GPU may be seeded
	// from a different texture: negative control), then runs the K = 3 frame (prev, next, anchor) on both engines.
	static K3Run RunK3(WarpCtx& ctx, const D1Fixture& f, const Config& cfg, bool lean, const TdV2Plane& seedCb,
	                   const TdV2Plane& seedCr, pl_tex gpuSeedTex, uint64_t seqBase)
	{
		OwnedTex tCur(ctx.gpu), tPrev(ctx.gpu), tNext(ctx.gpu), tDelta(ctx.gpu), tDeliv(ctx.gpu), tLumaW(ctx.gpu), tLumaD(ctx.gpu);
		Assert::IsTrue(UploadUvPair(ctx.gpu, tCur.tex, f.curCb, f.curCr));
		Assert::IsTrue(UploadUvPair(ctx.gpu, tPrev.tex, f.prevCb, f.prevCr));
		Assert::IsTrue(UploadUvPair(ctx.gpu, tNext.tex, f.nextCb, f.nextCr));
		const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
		const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
		Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tDelta.tex, f.cW, f.cH, fmtRG32, true, true, false, true));
		Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tDeliv.tex, f.cW, f.cH, fmtRGBA32, true, true, false, true));
		CellArr lw;
		CellArr ld;
		MakeLumaExports(f.cw, f.ch, lw, ld);
		const RefRole roles[kMaxBlendRefs] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::PrevPeak2, RefRole::Carry };
		if (lean)
		{
			Assert::IsTrue(UploadCellArrTex(ctx.gpu, tLumaW.tex, lw, f.cw, f.ch));
			Assert::IsTrue(UploadCellArrTex(ctx.gpu, tLumaD.tex, ld, f.cw, f.ch));
		}

		K3Run run;
		TdV2ChromaEngine cpu(cfg);
		ChromaProcessInput cSeed = MakeCpuInput(f, seqBase, seedCb, seedCr);
		cSeed.isAnchorFrame = true;
		cSeed.enableCarriedCfl = false;
		(void)cpu.ProcessFrame(cSeed, nullptr);
		ChromaProcessInput cIn = MakeCpuInput(f, seqBase + 1u, f.curCb, f.curCr);
		cIn.prevPeak = { &f.prevCb, &f.prevCr, &f.prevMf, false };
		cIn.nextPeak = { &f.nextCb, &f.nextCr, &f.nextMf, false };
		cIn.enableAnchorCanvasRef = true;
		cIn.enableCarriedCfl = false;
		cIn.hasAnchorReadMotion = true;
		cIn.anchorReadMotion = f.zeroMf;
		if (lean)
		{
			cIn.lumaCellWeights = &lw;
			cIn.lumaCellDiagC = &ld;
			cIn.lumaRefRoles = roles;
			cIn.lumaActiveRefCount = 3;
		}
		run.cpu = cpu.ProcessFrame(cIn, nullptr);
		Assert::AreEqual(static_cast<size_t>(3), run.cpu.activeRefCount, L"D1: CPU K=3 must use prev, next and the anchor canvas");
		Assert::IsTrue(run.cpu.anchorCanvasUsed, L"D1: CPU K=3 must read the anchor canvas (slot 2)");

		ChromaGuard g(ctx.gpu, cfg);
		ChromaGpuInput gSeed = MakeGpuInput(f, seqBase, gpuSeedTex);
		gSeed.isAnchorFrame = true;
		ChromaGpuOutput gSeedOut{};
		gSeedOut.outCodedDeltaTex = tDelta.tex;
		gSeedOut.outDeliveredUvTex = tDeliv.tex;
		Assert::IsTrue(g.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gSeed, gSeedOut, nullptr, nullptr), L"D1: GPU anchor seed failed");
		Assert::IsTrue(g.engine.HasChromaAnchor(), L"D1: GPU anchor bank must be seeded");
		ChromaGpuInput gIn = MakeGpuInput(f, seqBase + 1u, tCur.tex);
		gIn.prevPeak.cleanUvTex = tPrev.tex;
		gIn.prevPeak.lumaMotion = &f.prevMf;
		gIn.nextPeak.cleanUvTex = tNext.tex;
		gIn.nextPeak.lumaMotion = &f.nextMf;
		gIn.hasAnchorMotion = true;
		gIn.anchorLumaMotion = &f.zeroMf;
		if (lean)
		{
			gIn.lumaCellWeightsTex = tLumaW.tex;
			gIn.lumaCellDiagCTex = tLumaD.tex;
			gIn.lumaRefRoles = roles;
			gIn.lumaActiveRefCount = 3;
		}
		run.gpuInfo.outCodedDeltaTex = tDelta.tex;
		run.gpuInfo.outDeliveredUvTex = tDeliv.tex;
		run.gpuInfo.readbackCellDiagnostics = true;
		Assert::IsTrue(g.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gIn, run.gpuInfo, nullptr, nullptr), L"D1: GPU K=3 frame failed");
		Assert::IsTrue(run.gpuInfo.succeeded);
		Assert::AreEqual(static_cast<size_t>(3), run.gpuInfo.activeRefCount, L"D1: GPU K=3 must engage the anchor slot");
		Assert::AreEqual(lean, run.gpuInfo.usedLeanLumaReuse, L"D1: GPU lean engagement must follow the mode");
		Assert::IsTrue(DownloadDeliveredUv(ctx.gpu, tDeliv.tex, f.cW, f.cH, run.gpuCb, run.gpuCr));
		run.gpuInfo.outCodedDeltaTex = nullptr;
		run.gpuInfo.outDeliveredUvTex = nullptr;
		return run;
	}
}

	TEST_CLASS(TdV2Ptd2D1Tests)
	{
	public:
		// =========================================================================================================
		// D1: GPU chroma applies the CPU CHR-HIGH-4 anchor held-out veto, K = 3, reuse off and lean reuse.
		// Fixtures (anchor = the seed of the CPU canvas and of the GPU bank, Cb only changed, as the CPU checks Cb only):
		//   (a) matching anchor: no cell vetoed (expected set empty);
		//   (b) cell Pb = (1, 3): anchor Cb -= 2 M_cur inside the cell (anchor M ~ -M_cur: NCC ~ -1 < nccMin);
		//   (c) cell Pc = (4, 2): anchor Cb += s inside the cell, s = 2 x limit / fL, where limit is the CPU mean limit
		//       (kappa sqrt(max(A2 totalVar, q) gains.low), computed here with the production helpers) and fL the mean L-band
		//       response over the cell to a unit patch on that cell (measured with DecomposeActiveBands), so the cell's
		//       mean ratio is 2 (>= 1.25 asserted) and its neighbours' leakage stays <= 0.8 (asserted);
		//   (b)+(c) joint.
		// Asserts per fixture and mode: CPU counter == GPU counter == |expected set| (test-side formula); for (b) and (c)
		// the expected set contains Pb / Pc; GPU output == untouched CPU output within DerivedChromaFp32ParityBound(K = 3).
		// RED until blue D1: the field does not exist (build) and the GPU blends the vetoed anchor (outputs differ).
		// Negative control: GPU bank seeded with the joint anchor + a 3-code M-band pattern on a NON-vetoed cell while the
		// CPU canvas keeps the joint anchor: the output must exceed the same bound (the bound sees a slot-2 change far
		// smaller than a missed veto's -M_cur blend).
		// =========================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Ptd2_D1_GpuChromaAnchorHeldOutVetoMatchesCpuCountsCellsAndOutputs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ptd2_D1_GpuChromaAnchorHeldOutVetoMatchesCpuCountsCellsAndOutputs)
		{
			using namespace TdV2Ptd2D1Ns;
			WarpCtx ctx;
			ctx.AssertReady();
			const D1Fixture f = BuildFixture();
			const int pbX = 1;
			const int pbY = 3;
			const int pcX = 4;
			const int pcY = 2;
			const size_t pbIdx = static_cast<size_t>(pbY) * static_cast<size_t>(f.cw) + static_cast<size_t>(pbX);
			const size_t pcIdx = static_cast<size_t>(pcY) * static_cast<size_t>(f.cw) + static_cast<size_t>(pcX);
			const ActiveRect codedFull = ActiveRect::Full(f.cW, f.cH);

			// (b) mid-band structure change on Pb.
			const ThreeBandPlanes curBands = DecomposeActiveBands(f.curCb, codedFull, nullptr);
			// The patch is made zero-mean and linearly detrended (zero x/y dipole) over cell Pb so L-band blur
			// neither alters Pb's mean nor spills an L-band shift into adjacent cells (0,3)/(2,3).
			TdV2Plane ancMidCb = f.ancMatchCb;
			const ActiveRect rb = CellCodedRect(f, pbX, pbY);
			const double cxMid = 0.5 * static_cast<double>(rb.x0 + rb.x1 - 1);
			const double cyMid = 0.5 * static_cast<double>(rb.y0 + rb.y1 - 1);
			double mMean = 0.0;
			for (int y = rb.y0; y < rb.y1; ++y)
			{
				for (int x = rb.x0; x < rb.x1; ++x)
					mMean += curBands.M.at(x, y);
			}
			mMean /= static_cast<double>(rb.Width() * rb.Height());
			double sxx = 0.0, syy = 0.0, sxm = 0.0, sym = 0.0;
			for (int y = rb.y0; y < rb.y1; ++y)
			{
				for (int x = rb.x0; x < rb.x1; ++x)
				{
					const double dx = static_cast<double>(x) - cxMid;
					const double dy = static_cast<double>(y) - cyMid;
					const double dm = curBands.M.at(x, y) - mMean;
					sxx += dx * dx;
					syy += dy * dy;
					sxm += dx * dm;
					sym += dy * dm;
				}
			}
			const double slopeX = (sxx > 0.0) ? (sxm / sxx) : 0.0;
			const double slopeY = (syy > 0.0) ? (sym / syy) : 0.0;
			for (int y = rb.y0; y < rb.y1; ++y)
			{
				for (int x = rb.x0; x < rb.x1; ++x)
				{
					const double dx = static_cast<double>(x) - cxMid;
					const double dy = static_cast<double>(y) - cyMid;
					ancMidCb.at(x, y) -= 5.0 * (curBands.M.at(x, y) - mMean - slopeX * dx - slopeY * dy);
				}
			}

			// (c) coarse mean shift on Pc, sized from the CPU limit and the measured L response of a unit cell patch.
			const Config cfgOff = K3Config(false);
			const ChromaProcessInput limitIn = MakeCpuInput(f, 0u, f.curCb, f.curCr);
			const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains();
			const double dScale = DepthScale(cfgOff.sourceBits);
			const double q = dScale * dScale / 12.0;
			const RoundingCellStats a2 = ComputeRoundingCellStats(limitIn.estimatedStepDelta, limitIn.deadZonePhi, limitIn.zeroCoeffFraction);
			const double limit = ClampPixelBoundKappa(cfgOff.pixelBoundKappa) * std::sqrt((std::max)(a2.totalVar, q) * gains.low);
			const ActiveRect rc = CellCodedRect(f, pcX, pcY);
			TdV2Plane unitPatch(f.cW, f.cH, 0.0);
			for (int y = rc.y0; y < rc.y1; ++y)
			{
				for (int x = rc.x0; x < rc.x1; ++x)
					unitPatch.at(x, y) = 1.0;
			}
			const ThreeBandPlanes unitBands = DecomposeActiveBands(unitPatch, codedFull, nullptr);
			double fL = 0.0;
			for (int y = rc.y0; y < rc.y1; ++y)
			{
				for (int x = rc.x0; x < rc.x1; ++x)
					fL += unitBands.L.at(x, y);
			}
			fL /= static_cast<double>(rc.Width() * rc.Height());
			Assert::IsTrue(fL > 0.0 && limit > 0.0, L"D1 fixture: L response and mean limit must be positive");
			const double shift = 2.0 * limit / fL;
			Msg("D1 fixture: mean limit %.4f, unit-patch L response %.4f, Pc shift %.4f codes", limit, fL, shift);
			TdV2Plane ancMeanCb = f.ancMatchCb;
			for (int y = rc.y0; y < rc.y1; ++y)
			{
				for (int x = rc.x0; x < rc.x1; ++x)
					ancMeanCb.at(x, y) += shift;
			}
			TdV2Plane ancBothCb = ancMidCb;
			for (int y = rc.y0; y < rc.y1; ++y)
			{
				for (int x = rc.x0; x < rc.x1; ++x)
					ancBothCb.at(x, y) += shift;
			}

			struct Case
			{
				const char* name;
				const TdV2Plane* ancCb;
				int mustContain;   // -1 none, else a cell index that the expected set must contain
				int mustContain2;
			};
			const Case cases[4] = {
				{ "match", &f.ancMatchCb, -1, -1 },
				{ "midPb", &ancMidCb, static_cast<int>(pbIdx), -1 },
				{ "meanPc", &ancMeanCb, static_cast<int>(pcIdx), -1 },
				{ "both", &ancBothCb, static_cast<int>(pbIdx), static_cast<int>(pcIdx) }
			};

			uint64_t seq = 52000u;
			for (bool lean : { false, true })
			{
				const Config cfg = K3Config(lean);
				for (const Case& cs : cases)
				{
					const VetoStats vs = ComputeVetoStats(f, *cs.ancCb, cfg, limitIn);
					const size_t expected = CountSet(vs.expectVeto);
					if (cs.mustContain < 0)
						Assert::AreEqual(static_cast<size_t>(0), expected, L"D1 (a): the matching anchor must veto no cell (test formula)");
					if (cs.mustContain >= 0)
						Assert::IsTrue(vs.expectVeto[static_cast<size_t>(cs.mustContain)] != 0u, L"D1: Pb/Pc must be in the expected set");
					if (cs.mustContain2 >= 0)
						Assert::IsTrue(vs.expectVeto[static_cast<size_t>(cs.mustContain2)] != 0u, L"D1: Pc must be in the expected set");
					Logger::WriteMessage(cs.name);
					Msg("D1 lean %.0f: expected vetoed cells %.0f", lean ? 1.0 : 0.0, static_cast<double>(expected));

					OwnedTex tAnc(ctx.gpu);
					Assert::IsTrue(UploadUvPair(ctx.gpu, tAnc.tex, *cs.ancCb, f.ancMatchCr));
					const K3Run run = RunK3(ctx, f, cfg, lean, *cs.ancCb, f.ancMatchCr, tAnc.tex, seq);
					seq += 10u;

					// Counters: CPU == GPU == the independent expected set size.
					Assert::AreEqual(expected, run.cpu.anchorHeldOutVetoCells, L"D1: CPU anchorHeldOutVetoCells must equal the formula's set");
					Assert::AreEqual(expected, run.gpuInfo.anchorHeldOutVetoCells, L"D1: GPU anchorHeldOutVetoCells must equal the formula's set");

					// Outputs: GPU vs untouched CPU at the OD-26 derived K = 3 bound, per cell (a per-cell veto mismatch shows
					// up in that cell).
					const ChromaPlaneStats st = ChromaStatsOf({ &f.curCb, &f.curCr, &f.prevCb, &f.prevCr, &f.nextCb, &f.nextCr,
						cs.ancCb, &f.ancMatchCr });
					const double bound = DerivedChromaFp32ParityBound(3, st, ChromaPooledCellSamples(cfg, 2, 2));
					for (int cy = 0; cy < f.ch; ++cy)
					{
						for (int cx = 0; cx < f.cw; ++cx)
						{
							const ActiveRect r = CellCodedRect(f, cx, cy);
							double dCell = 0.0;
							for (int y = r.y0; y < r.y1; ++y)
							{
								for (int x = r.x0; x < r.x1; ++x)
								{
									dCell = (std::max)(dCell, std::fabs(run.gpuCb.at(x, y) - run.cpu.outputCb.at(x, y)));
									dCell = (std::max)(dCell, std::fabs(run.gpuCr.at(x, y) - run.cpu.outputCr.at(x, y)));
								}
							}
							Assert::IsTrue(dCell <= bound,
								Msg("D1: cell (%.0f,%.0f) |GPU-CPU| %.6f > derived K=3 bound %.6f", cx, cy, dCell, bound).c_str());
						}
					}
				}
			}

			// Negative control (joint anchor, reuse off): perturb the GPU bank only, on a cell the formula keeps.
			{
				const Config cfg = K3Config(false);
				const VetoStats vs = ComputeVetoStats(f, ancBothCb, cfg, limitIn);
				int keepX = -1;
				int keepY = -1;
				for (int cy = 0; cy < f.ch && keepX < 0; ++cy)
				{
					for (int cx = 0; cx < f.cw && keepX < 0; ++cx)
					{
						const size_t ci = static_cast<size_t>(cy) * static_cast<size_t>(f.cw) + static_cast<size_t>(cx);
						if (vs.expectVeto[ci] == 0u && cx > 0 && cy > 0 && cx < f.cw - 1 && cy < f.ch - 1)
						{
							keepX = cx;
							keepY = cy;
						}
					}
				}
				Assert::IsTrue(keepX >= 0, L"D1 negative control: no interior kept cell");
				TdV2Plane pertCb = ancBothCb;
				const ActiveRect rk = CellCodedRect(f, keepX, keepY);
				for (int y = rk.y0; y < rk.y1; ++y)
				{
					for (int x = rk.x0; x < rk.x1; ++x)
						pertCb.at(x, y) += 3.0 * std::sin(2.0 * kPi * x / 6.0) * std::cos(2.0 * kPi * y / 7.0);
				}
				OwnedTex tPert(ctx.gpu);
				Assert::IsTrue(UploadUvPair(ctx.gpu, tPert.tex, pertCb, f.ancMatchCr));
				const K3Run run = RunK3(ctx, f, cfg, false, ancBothCb, f.ancMatchCr, tPert.tex, seq);
				const ChromaPlaneStats st = ChromaStatsOf({ &f.curCb, &f.curCr, &f.prevCb, &f.prevCr, &f.nextCb, &f.nextCr,
					&ancBothCb, &f.ancMatchCr });
				const double bound = DerivedChromaFp32ParityBound(3, st, ChromaPooledCellSamples(cfg, 2, 2));
				const double d = MaxAbsDiff(run.gpuCb, run.cpu.outputCb);
				Assert::IsTrue(d > bound,
					Msg("D1 negative control: perturbed GPU slot-2 anchor |GPU-CPU| Cb %.6f must exceed %.6f", d, bound).c_str());
			}
			ctx.AssertCleanLog("Ptd2_D1_GpuChromaAnchorHeldOutVetoMatchesCpuCountsCellsAndOutputs");
		}

		// CF-1132 #8: When anchorSlotK >= 0 with readbackCellDiagnostics = false and enableGpuCounterSummary = false,
		// TdV2ChromaGpuEngine must NOT allocate chCounterSummaryTex_ (keeping AllocatedPersistentVramBytes()
		// <= EstimatedPersistentVramBytes(..., false, false)) while STILL executing td_v2_c1e_anchor_veto identically
		// to the diagnostic-readback run. Negative controls: (a) enabling enableGpuCounterSummary allocates
		// chCounterSummaryTex_ (+48 bytes), and (b) matching anchor produces different Pb output (proving veto ran).
		BEGIN_TEST_METHOD_ATTRIBUTE(AnchorVetoSkipsCounterTextureAllocationWhenDiagnosticsDisabled)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AnchorVetoSkipsCounterTextureAllocationWhenDiagnosticsDisabled)
		{
			using namespace TdV2Ptd2D1Ns;
			WarpCtx ctx;
			ctx.AssertReady();
			const D1Fixture f = BuildFixture();
			const ActiveRect codedFull = ActiveRect::Full(f.cW, f.cH);
			const ThreeBandPlanes curBands = DecomposeActiveBands(f.curCb, codedFull, nullptr);
			const int pbX = 1;
			const int pbY = 3;
			const ActiveRect rb = CellCodedRect(f, pbX, pbY);
			TdV2Plane ancMidCb = f.ancMatchCb;
			const double cxMid = 0.5 * static_cast<double>(rb.x0 + rb.x1 - 1);
			const double cyMid = 0.5 * static_cast<double>(rb.y0 + rb.y1 - 1);
			double mMean = 0.0;
			for (int y = rb.y0; y < rb.y1; ++y)
				for (int x = rb.x0; x < rb.x1; ++x)
					mMean += curBands.M.at(x, y);
			mMean /= static_cast<double>(rb.Width() * rb.Height());
			double sxx = 0.0, syy = 0.0, sxm = 0.0, sym = 0.0;
			for (int y = rb.y0; y < rb.y1; ++y)
			{
				for (int x = rb.x0; x < rb.x1; ++x)
				{
					const double dx = static_cast<double>(x) - cxMid;
					const double dy = static_cast<double>(y) - cyMid;
					const double dm = curBands.M.at(x, y) - mMean;
					sxx += dx * dx;
					syy += dy * dy;
					sxm += dx * dm;
					sym += dy * dm;
				}
			}
			const double slopeX = (sxx > 0.0) ? (sxm / sxx) : 0.0;
			const double slopeY = (syy > 0.0) ? (sym / syy) : 0.0;
			for (int y = rb.y0; y < rb.y1; ++y)
			{
				for (int x = rb.x0; x < rb.x1; ++x)
				{
					const double dx = static_cast<double>(x) - cxMid;
					const double dy = static_cast<double>(y) - cyMid;
					ancMidCb.at(x, y) -= 5.0 * (curBands.M.at(x, y) - mMean - slopeX * dx - slopeY * dy);
				}
			}

			OwnedTex tCur(ctx.gpu);
			OwnedTex tPrev(ctx.gpu);
			OwnedTex tNext(ctx.gpu);
			OwnedTex tAncMid(ctx.gpu);
			OwnedTex tAncMatch(ctx.gpu);
			OwnedTex tDelta(ctx.gpu);
			OwnedTex tDeliv(ctx.gpu);
			OwnedTex tMotVec(ctx.gpu);
			OwnedTex tMotMeta(ctx.gpu);
			OwnedTex tPrior(ctx.gpu);
			Assert::IsTrue(UploadUvPair(ctx.gpu, tCur.tex, f.curCb, f.curCr));
			Assert::IsTrue(UploadUvPair(ctx.gpu, tPrev.tex, f.prevCb, f.prevCr));
			Assert::IsTrue(UploadUvPair(ctx.gpu, tNext.tex, f.nextCb, f.nextCr));
			Assert::IsTrue(UploadUvPair(ctx.gpu, tAncMid.tex, ancMidCb, f.ancMatchCr));
			Assert::IsTrue(UploadUvPair(ctx.gpu, tAncMatch.tex, f.ancMatchCb, f.ancMatchCr));

			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tDelta.tex, f.cW, f.cH, fmtRG32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tDeliv.tex, f.cW, f.cH, fmtRGBA32, true, true, false, true));

			// Pre-pack GPU motion and cellPrior textures so ZERO CPU-staging persistent textures are allocated.
			const size_t motCells = static_cast<size_t>(3 * f.cw) * static_cast<size_t>(f.ch);
			std::vector<float> motVecBuf(motCells * 4u, 0.0f);
			std::vector<float> motMetaBuf(motCells * 4u, 0.0f);
			const CellMotionField* mfs[3] = { &f.prevMf, &f.nextMf, &f.zeroMf };
			for (int slot = 0; slot < 3; ++slot)
			{
				const CellMotionField& mf = *mfs[slot];
				for (int cy = 0; cy < f.ch; ++cy)
				{
					for (int cx = 0; cx < f.cw; ++cx)
					{
						const size_t srcIdx = static_cast<size_t>(cy) * static_cast<size_t>(f.cw) + static_cast<size_t>(cx);
						const size_t dst = static_cast<size_t>(cy) * static_cast<size_t>(3 * f.cw)
							+ static_cast<size_t>(slot * f.cw + cx);
						motVecBuf[dst * 4u + 0u] = static_cast<float>(mf.vx[srcIdx]);
						motVecBuf[dst * 4u + 1u] = static_cast<float>(mf.vy[srcIdx]);
						motVecBuf[dst * 4u + 2u] = static_cast<float>(mf.camVx[srcIdx]);
						motVecBuf[dst * 4u + 3u] = static_cast<float>(mf.camVy[srcIdx]);
						motMetaBuf[dst * 4u + 0u] = static_cast<float>(static_cast<int>(mf.cls[srcIdx]));
						motMetaBuf[dst * 4u + 1u] = mf.valid[srcIdx] ? 1.0f : 0.0f;
						motMetaBuf[dst * 4u + 2u] = mf.confidence.empty() ? 1.0f : static_cast<float>(mf.confidence[srcIdx]);
						motMetaBuf[dst * 4u + 3u] = 0.0f;
					}
				}
			}
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tMotVec.tex, 3 * f.cw, f.ch, fmtRGBA32, true, false, true, false));
			Assert::IsTrue(Detail::UploadFloats(ctx.gpu, tMotVec.tex, motVecBuf.data()));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tMotMeta.tex, 3 * f.cw, f.ch, fmtRGBA32, true, false, true, false));
			Assert::IsTrue(Detail::UploadFloats(ctx.gpu, tMotMeta.tex, motMetaBuf.data()));

			const size_t numCells = static_cast<size_t>(f.cw) * static_cast<size_t>(f.ch);
			std::vector<float> priorBuf(numCells * 4u, 0.0f);
			for (size_t i = 0; i < numCells; ++i)
				priorBuf[i * 4u + 2u] = 1.0f;
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tPrior.tex, f.cw, f.ch, fmtRGBA32, true, false, true, false));
			Assert::IsTrue(Detail::UploadFloats(ctx.gpu, tPrior.tex, priorBuf.data()));

			auto runAnchor = [&](bool enableCounterSummary, bool readbackDiag, pl_tex ancTex, uint64_t seqBase,
				uint64_t& outAllocBytes, size_t& outVetoCells, TdV2Plane& outCb) {
				Config cfg = K3Config(false);
				cfg.enableGpuCounterSummary = enableCounterSummary;
				ChromaGuard guard(ctx.gpu, cfg);

				ChromaGpuInput seedIn = MakeGpuInput(f, seqBase, ancTex);
				seedIn.isAnchorFrame = true;
				seedIn.motionVecTex = tMotVec.tex;
				seedIn.motionMetaTex = tMotMeta.tex;
				seedIn.cellPriorTex = tPrior.tex;
				ChromaGpuOutput seedOut{};
				seedOut.outCodedDeltaTex = tDelta.tex;
				seedOut.outDeliveredUvTex = tDeliv.tex;
				Assert::IsTrue(guard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, seedIn, seedOut, nullptr, nullptr),
					L"anchor seed failed");

				ChromaGpuInput frameIn = MakeGpuInput(f, seqBase + 1u, tCur.tex);
				frameIn.prevPeak.cleanUvTex = tPrev.tex;
				frameIn.prevPeak.lumaMotion = &f.prevMf;
				frameIn.nextPeak.cleanUvTex = tNext.tex;
				frameIn.nextPeak.lumaMotion = &f.nextMf;
				frameIn.hasAnchorMotion = true;
				frameIn.anchorLumaMotion = &f.zeroMf;
				frameIn.motionVecTex = tMotVec.tex;
				frameIn.motionMetaTex = tMotMeta.tex;
				frameIn.cellPriorTex = tPrior.tex;

				ChromaGpuOutput frameOut{};
				frameOut.outCodedDeltaTex = tDelta.tex;
				frameOut.outDeliveredUvTex = tDeliv.tex;
				frameOut.readbackCellDiagnostics = readbackDiag;
				Assert::IsTrue(guard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, frameIn, frameOut, nullptr, nullptr),
					L"K=3 anchor frame failed");
				Assert::AreEqual(static_cast<size_t>(3), frameOut.activeRefCount, L"anchor slot must be active");

				outAllocBytes = guard.engine.AllocatedPersistentVramBytes();
				outVetoCells = frameOut.anchorHeldOutVetoCells;
				TdV2Plane dummyCr;
				Assert::IsTrue(DownloadDeliveredUv(ctx.gpu, tDeliv.tex, f.cW, f.cH, outCb, dummyCr));
			};

			Config cfgNoDiag = K3Config(false);
			cfgNoDiag.enableGpuCounterSummary = false;
			const uint64_t estNoDiag = TdV2ChromaGpuEngine::EstimatedPersistentVramBytes(
				f.lumaW, f.lumaH, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfgNoDiag, false, false);

			uint64_t allocNoDiag = 0;
			size_t vetoNoDiag = 0;
			TdV2Plane cbNoDiag;
			runAnchor(false, false, tAncMid.tex, 61000u, allocNoDiag, vetoNoDiag, cbNoDiag);

			Assert::IsTrue(allocNoDiag <= estNoDiag,
				Msg("CF-1132 #8: AllocatedPersistentVramBytes %.0f must be <= EstimatedPersistentVramBytes %.0f",
					static_cast<double>(allocNoDiag), static_cast<double>(estNoDiag)).c_str());

			// Negative control (a): enabling enableGpuCounterSummary allocates chCounterSummaryTex_ (+48 bytes).
			uint64_t allocWithSummary = 0;
			size_t vetoWithSummary = 0;
			TdV2Plane cbWithSummary;
			runAnchor(true, false, tAncMid.tex, 61010u, allocWithSummary, vetoWithSummary, cbWithSummary);
			Assert::IsTrue(allocWithSummary > allocNoDiag,
				Msg("negative control: enableGpuCounterSummary=true allocates chCounterSummaryTex_ (%.0f vs %.0f)",
					static_cast<double>(allocWithSummary), static_cast<double>(allocNoDiag)).c_str());

			// Verify td_v2_c1e_anchor_veto STILL executed on the no-diag run: Pb pixels match readback=true
			// bit-for-bit AND readback=true confirms veto count > 0, while matching-anchor control differs at Pb.
			uint64_t allocReadback = 0;
			size_t vetoReadback = 0;
			TdV2Plane cbReadback;
			runAnchor(false, true, tAncMid.tex, 61020u, allocReadback, vetoReadback, cbReadback);
			Assert::IsTrue(vetoReadback >= 1u, L"control: ancMidCb triggers anchor held-out veto on Pb");
			Assert::IsTrue(MaxAbsDiff(cbNoDiag, cbReadback) <= 1e-6,
				L"CF-1132 #8: no-diag run must execute td_v2_c1e_anchor_veto identically to diagnostic run");

			uint64_t allocMatch = 0;
			size_t vetoMatch = 0;
			TdV2Plane cbMatch;
			runAnchor(false, true, tAncMatch.tex, 61030u, allocMatch, vetoMatch, cbMatch);
			Assert::AreEqual(static_cast<size_t>(0), vetoMatch, L"control: matching anchor vetoes 0 cells");
			double diffPb = 0.0;
			for (int y = rb.y0; y < rb.y1; ++y)
			{
				for (int x = rb.x0; x < rb.x1; ++x)
					diffPb = (std::max)(diffPb, std::fabs(cbNoDiag.at(x, y) - cbMatch.at(x, y)));
			}
			Assert::IsTrue(diffPb > 1e-3,
				Msg("negative control: vetoed Pb must differ from un-vetoed match anchor (diff=%.6f)", diffPb).c_str());
			ctx.AssertCleanLog("AnchorVetoSkipsCounterTextureAllocationWhenDiagnosticsDisabled");
		}
	};
}
