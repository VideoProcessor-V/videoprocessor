// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-TD red tests, kind (a): BEHAVIOURAL tests that use only APIs present at c9a7edae8
// (contract: P-TD specification; "DECISIONS 12-05", C8b and API CONTRACT override earlier text).
// Each test must build at baseline and FAIL there for the defect it targets; its controls pass at baseline.
//   C1  Pass-4 smooth-guard scratch aliases the DPB Kalman reference at K = 1 (WARP; K = 2 control).
//   C8  No carry / anchor / bank writes without an upstream split (CPU + WARP; split control).
//   C8b No split -> fine (H) band untouched, i.e. exactly the per-frame L+M-only result (CPU + WARP; split control).
//   C6  Layer-4 add-back law in quadrature: decorrelated grain retention >= 0.98 (CPU + WARP parity).
//   C7  Smooth Layer-4 guard must not dilute an isolated violating cell; ring monotone; seam bound; ring visibility.
//   P-TD2 C7m  the same for a slowly moving object on a static background.
//   P-TD2 D2-counter  chroma guard counter == brute-force unique Cb-or-Cr cell union (OD-10; green at baseline expected).
// Kind (b) (new API names) lives in TdV2PtdContractTests.cpp and builds only after blue lands.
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
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Metrics.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/GrainVisibilityMeasure.h>

#include <algorithm>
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
namespace TdV2PtdRedNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	// Existing derived CPU/GPU parity bound of the TD v2 luma path: 1e-3 of a 10-bit code (plan s3.2 TD-S5;
	// TdV2GpuWarpTests.cpp kGpuCpuParityTol). RealTime compact bands use it on the RMSE (TdV2GpuWarpTests H7a, PROD-9.3).
	constexpr double kGpuCpuParityTol = 1e-3;
	// Zero-copy ProcessFrameGpu vs CPU-upload ProcessFrame wrapper on the SAME GPU engine code (TdV2GpuWarpTests test 8).
	constexpr double kZeroCopyWrapperTol = 1e-4;
	// The guard's own retention law (TdGuardPort::kMinVarianceRetention = 0.98^2: refs/111 s7.3 RMS within 2 %).
	constexpr double kRetentionStd = 0.98;
	// Strictly numerical FP64 rounding guard (matching the 1e-9 FP64 tolerance on the bilinear slope bound below):
	// when TestHighPass matches DecomposeActiveBands (d_meas == 0), the exact quadratic root A(f) = 0.98^2 Vi +
	// (outputY - candOut) pedestal subtraction can round down by ~1e-13 below 0.9800000000000000.
	constexpr double kFp64RoundTol = 1e-9;
	// Production U2 fine split: H = clean - G(kSigmaFine = 1.0 px) clean (TdV2ReferenceEngine.h ThreeBandPlanes).
	// The test re-implements that stated cut-off independently (separable Gaussian, clamped edges).
	constexpr double kTestFineCutSigma = 1.0;

	static std::wstring W(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}

	static std::wstring Fmt(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		Logger::WriteMessage(buf);
		return W(buf);
	}

	// ---- Deterministic D3D11 WARP context (zero silent skips) ----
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

	struct GpuEng
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine engine;

		GpuEng(pl_gpu g, const Config& cfg)
			: gpu(g), engine(cfg)
		{
		}

		~GpuEng()
		{
			engine.Release(gpu);
		}

		GpuEng(const GpuEng&) = delete;
		GpuEng& operator=(const GpuEng&) = delete;
	};

	struct ChromaGpuEng
	{
		pl_gpu gpu = nullptr;
		TdV2ChromaGpuEngine engine;

		ChromaGpuEng(pl_gpu g, const Config& cfg)
			: gpu(g), engine(cfg)
		{
		}

		~ChromaGpuEng()
		{
			engine.Release(gpu);
		}

		ChromaGpuEng(const ChromaGpuEng&) = delete;
		ChromaGpuEng& operator=(const ChromaGpuEng&) = delete;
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

	// ---- Fixtures ----
	static double TexturedSample(double x, double y)
	{
		const double base = 460.0 + 85.0 * std::sin(2.0 * kPi * x / 67.0 + 0.3) * std::cos(2.0 * kPi * y / 59.0 - 0.2);
		const double mid = 24.0 * std::sin(2.0 * kPi * (x / 11.0 + y / 15.0) + 0.7);
		const double fine = 15.0 * std::sin(2.0 * kPi * (x / 4.3 + y / 6.7) + 0.4);
		return base + mid + fine;
	}

	static TdV2Plane TexturedScene(int w, int h, double scale)
	{
		TdV2Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
				p.at(x, y) = scale * TexturedSample(static_cast<double>(x), static_cast<double>(y));
		}
		return p;
	}

	// A smooth wall: no fine-band texture, so the fine band of the fixture is its grain alone.
	static TdV2Plane SmoothScene(int w, int h, double scale)
	{
		TdV2Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
				p.at(x, y) = scale * (420.0 + 0.4 * static_cast<double>(x) + 0.3 * static_cast<double>(y));
		}
		return p;
	}

	// Known synthetic grain field: Gaussian, white (delta correlation kernel), exact sample RMS sigma.
	static TdV2Plane WhiteGrain(int w, int h, double sigma, uint32_t seed)
	{
		TdV2Plane g(w, h, 0.0);
		std::mt19937 rng(seed);
		std::normal_distribution<double> nd(0.0, 1.0);
		for (double& v : g.v)
			v = nd(rng);
		double mean = 0.0;
		for (double v : g.v)
			mean += v;
		mean /= static_cast<double>(g.v.size());
		double sq = 0.0;
		for (double& v : g.v)
		{
			v -= mean;
			sq += v * v;
		}
		const double s = std::sqrt(sq / static_cast<double>(g.v.size()));
		for (double& v : g.v)
			v *= sigma / s;
		return g;
	}

	static TdV2Plane Add(const TdV2Plane& a, const TdV2Plane& b, double kb = 1.0)
	{
		TdV2Plane o = a;
		for (size_t i = 0; i < o.v.size(); ++i)
			o.v[i] += kb * b.v[i];
		return o;
	}

	static TdV2Plane Sub(const TdV2Plane& a, const TdV2Plane& b)
	{
		return Add(a, b, -1.0);
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h)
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

	static double Rmse(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h)
			return std::numeric_limits<double>::infinity();
		double s = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			s += (a.v[i] - b.v[i]) * (a.v[i] - b.v[i]);
		return std::sqrt(s / static_cast<double>(a.v.size()));
	}

	// Independent test-side fine band: x - G(sigma) x, separable Gaussian radius ceil(3 sigma) (BandFromBase.h:79-83), clamped edges.
	static TdV2Plane TestHighPass(const TdV2Plane& p, double sigma)
	{
		const int r = (std::max)(1, static_cast<int>(std::ceil(3.0 * sigma)));
		std::vector<double> k(static_cast<size_t>(2 * r + 1));
		double sum = 0.0;
		for (int i = -r; i <= r; ++i)
		{
			k[static_cast<size_t>(i + r)] = std::exp(-0.5 * i * i / (sigma * sigma));
			sum += k[static_cast<size_t>(i + r)];
		}
		for (double& v : k)
			v /= sum;
		TdV2Plane t(p.w, p.h, 0.0);
		TdV2Plane o(p.w, p.h, 0.0);
		for (int y = 0; y < p.h; ++y)
		{
			for (int x = 0; x < p.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i)
					acc += k[static_cast<size_t>(i + r)] * p.at((std::max)(0, (std::min)(p.w - 1, x + i)), y);
				t.at(x, y) = acc;
			}
		}
		for (int y = 0; y < p.h; ++y)
		{
			for (int x = 0; x < p.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i)
					acc += k[static_cast<size_t>(i + r)] * t.at(x, (std::max)(0, (std::min)(p.h - 1, y + i)));
				o.at(x, y) = p.at(x, y) - acc;
			}
		}
		return o;
	}

	static double CellMeanSquare(const TdV2Plane& p, int cx, int cy, int cellPx)
	{
		double s = 0.0;
		size_t n = 0;
		for (int y = cy * cellPx; y < (std::min)(p.h, (cy + 1) * cellPx); ++y)
		{
			for (int x = cx * cellPx; x < (std::min)(p.w, (cx + 1) * cellPx); ++x)
			{
				s += p.at(x, y) * p.at(x, y);
				++n;
			}
		}
		return n > 0 ? s / static_cast<double>(n) : 0.0;
	}

	// Measurement bias of the independent test band vs the production band on the fixture grain:
	// d_meas = |1 - std(H_test(G)) / std(H_prod(G))| (H_prod = production DecomposeActiveBands(G).H).
	static double MeasureBandBias(const TdV2Plane& grain)
	{
		const ThreeBandPlanes prod = DecomposeActiveBands(grain, ActiveRect::Full(grain.w, grain.h), nullptr);
		const TdV2Plane test = TestHighPass(grain, kTestFineCutSigma);
		double ep = 0.0;
		double et = 0.0;
		for (size_t i = 0; i < grain.v.size(); ++i)
		{
			ep += prod.H.v[i] * prod.H.v[i];
			et += test.v[i] * test.v[i];
		}
		return std::fabs(1.0 - std::sqrt(et / ep));
	}

	// The spec's literal measurement bias |1 - std(H(H(G))) / std(H(G))| (logged only; see report question).
	static double SpecIdempotenceBias(const TdV2Plane& grain)
	{
		const TdV2Plane h1 = TestHighPass(grain, kTestFineCutSigma);
		const TdV2Plane h2 = TestHighPass(h1, kTestFineCutSigma);
		double e1 = 0.0;
		double e2 = 0.0;
		for (size_t i = 0; i < h1.v.size(); ++i)
		{
			e1 += h1.v[i] * h1.v[i];
			e2 += h2.v[i] * h2.v[i];
		}
		return std::fabs(1.0 - std::sqrt(e2 / e1));
	}

	// Per-cell Layer-4 retention as the guard defines it: the add-back (outputY - candOut) is already a fine-band
	// operand f * (inH - outH), so it is NOT re-filtered: restoredH = H_test(candOut) + (outputY - candOut).
	// rho_cell = sqrt(E_cell[restoredH^2] / E_cell[H_test(receivedY)^2]).
	struct RetentionField
	{
		std::vector<double> rho;
		std::vector<double> rhoNoGuard;
	};

	static RetentionField MeasureRetention(const TdV2Plane& receivedY, const TdV2Plane& candOut, const TdV2Plane& outputY,
	                                       int cellsW, int cellsH, int cellPx)
	{
		const TdV2Plane hIn = TestHighPass(receivedY, kTestFineCutSigma);
		const TdV2Plane hCand = TestHighPass(candOut, kTestFineCutSigma);
		const TdV2Plane restored = Add(hCand, Sub(outputY, candOut));
		RetentionField rf;
		rf.rho.assign(static_cast<size_t>(cellsW * cellsH), 0.0);
		rf.rhoNoGuard.assign(static_cast<size_t>(cellsW * cellsH), 0.0);
		for (int cy = 0; cy < cellsH; ++cy)
		{
			for (int cx = 0; cx < cellsW; ++cx)
			{
				const double ein = CellMeanSquare(hIn, cx, cy, cellPx);
				const size_t ci = static_cast<size_t>(cy) * cellsW + cx;
				rf.rho[ci] = std::sqrt(CellMeanSquare(restored, cx, cy, cellPx) / ein);
				rf.rhoNoGuard[ci] = std::sqrt(CellMeanSquare(hCand, cx, cy, cellPx) / ein);
			}
		}
		return rf;
	}

	static GpuProcessResult RunGpu(WarpCtx& ctx, GpuEng& eng, const FrameProcessInput& in, StandInRegistry* si)
	{
		GpuProcessResult r = eng.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, si);
		Assert::IsTrue(r.succeeded, W("GPU ProcessFrame failed: " + r.lastError).c_str());
		return r;
	}

	// =====================================================================================
	// C6 / C7 decorrelated-grain fixture (split mode, so C8b does not apply):
	//   receivedY = cleanY = S + G (all grain leaked into the "clean" plane, ownGrain = 0),
	//   retainedGrainVar reports that leaked grain (white-noise variance, generous so the guard target is the input's
	//   own fine energy T = min(inFineE, leakedFineE) = inFineE), and the peak references carry INDEPENDENT grain
	//   (G_prev, G_next): TD fuses them, so its fine band carries foreign, decorrelated grain.
	// =====================================================================================
	struct DecorrelatedFixture
	{
		int w = 0;
		int h = 0;
		int cellPx = kCanonicalBlockPx;
		int cellsW = 0;
		int cellsH = 0;
		TdV2Plane scene;
		TdV2Plane grain;
		TdV2Plane receivedY;
		TdV2Plane prevRef;
		TdV2Plane nextRef;
		CellMotionField still;
		std::vector<double> retainedGrainVar;
	};

	static DecorrelatedFixture MakeDecorrelatedFixture(int cellsW, int cellsH, double sigma, int sourceBits, uint32_t seed)
	{
		DecorrelatedFixture f;
		f.cellsW = cellsW;
		f.cellsH = cellsH;
		f.w = cellsW * f.cellPx;
		f.h = cellsH * f.cellPx;
		f.scene = SmoothScene(f.w, f.h, DepthScale(sourceBits));
		f.grain = WhiteGrain(f.w, f.h, sigma, seed);
		f.receivedY = Add(f.scene, f.grain);
		// Better-coded peaks: their independent grain is 0.6 of the current RMS, so TD trusts them and its fused fine band
		// carries mostly FOREIGN grain (decorrelated from inH) at well below the input's energy.
		f.prevRef = Add(f.scene, WhiteGrain(f.w, f.h, 0.6 * sigma, seed + 101u));
		f.nextRef = Add(f.scene, WhiteGrain(f.w, f.h, 0.6 * sigma, seed + 202u));
		f.still = CellMotionField::Uniform(cellsW, cellsH, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		// Leaked grain report: twice the true white variance, so T = min(inFineE, 2 sigma^2 * gainFine) = inFineE.
		f.retainedGrainVar.assign(static_cast<size_t>(cellsW * cellsH), 2.0 * sigma * sigma);
		return f;
	}

	static FrameProcessInput MakeDecorrelatedInput(const DecorrelatedFixture& f, int sourceBits)
	{
		FrameProcessInput in;
		in.seq = 1;
		in.receivedY = f.receivedY;
		in.hasCleanSplit = true;
		in.cleanY = f.receivedY;
		in.retainedGrainVar = f.retainedGrainVar;
		in.activeRect = ActiveRect::Full(f.w, f.h);
		in.hasStepPrior = true;
		in.estimatedStepDelta = 24.0 * DepthScale(sourceBits);
		in.deadZonePhi = kDeadZonePhiInter;
		in.zeroCoeffFraction = 0.35;
		in.prevPeak.cleanPlane = &f.prevRef;
		in.prevPeak.motion = &f.still;
		in.nextPeak.cleanPlane = &f.nextRef;
		in.nextPeak.motion = &f.still;
		return in;
	}

	static Config DecorrelatedConfig(int sourceBits, bool smoothGuard)
	{
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.enableLongAnchor = false;
		cfg.enableCarryForward = false;
		cfg.enableA2eEmpiricalPrior = false;
		cfg.sourceBits = sourceBits;
		cfg.enableSmoothLayer4Guard = smoothGuard;
		// A2 skips the Layer-2/3 leak budget, so the blend really removes the leaked grain and Layer 4 must restore it
		// (precedent: TdV2ReferenceEngineTests HonestFourLayer sub-case C "force blend so Layer-4 guard genuinely fires").
		cfg.estimator = VarianceEstimator::A2_RoundingCells;
		return cfg;
	}

	TEST_CLASS(TdV2PtdRedTests)
	{
	public:
		// =========================================================================
		// C6: decorrelated grain -> restored fine-band retention >= 0.98 per guarded cell (CPU) + GPU parity.
		// RED at c9a7edae8: the linear std-dev law assumes corr(inH, outH) = 1 and under-restores decorrelated grain.
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Ptd_C6_DecorrelatedGrainRetentionMeetsGuardBarCpuAndWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ptd_C6_DecorrelatedGrainRetentionMeetsGuardBarCpuAndWarp)
		{
			WarpCtx ctx;
			ctx.AssertReady();
			struct Case
			{
				double sigma;
				int bits;
			};
			// Grain RMS 2 / 4 / 8 codes at 10-bit and the 8-code grain at 12-bit (x DepthScale(12) = 4).
			const Case cases[] = { { 2.0, 10 }, { 4.0, 10 }, { 8.0, 10 }, { 32.0, 12 } };
			for (const Case& cs : cases)
			{
				const DecorrelatedFixture f = MakeDecorrelatedFixture(4, 4, cs.sigma, cs.bits, 6100u + static_cast<uint32_t>(cs.sigma));
				const Config cfg = DecorrelatedConfig(cs.bits, true);
				const FrameProcessInput in = MakeDecorrelatedInput(f, cs.bits);
				TdV2ReferenceEngine cpu(cfg);
				StandInRegistry si;
				const FrameProcessResult r = cpu.ProcessFrame(in, &si);

				// Engagement (fail closed): fusion ran with both refs, the guard intervened on every cell.
				const size_t numCells = static_cast<size_t>(f.cellsW * f.cellsH);
				Fmt("C6 sigma %.1f: refs %.0f, guard cells %.0f, fused RMSE %.4f", cs.sigma, static_cast<double>(r.activeRefCount),
					static_cast<double>(r.guardViolationCells), Rmse(r.outputClean, f.receivedY));
				Assert::AreEqual(static_cast<size_t>(2), r.activeRefCount, L"C6: both decorrelated refs must be fused");
				Assert::IsTrue(si.IsActive(StandInKind::GrainGuardW4c), L"C6: Layer-4 guard must run");
				Assert::AreEqual(numCells, r.guardViolationCells, L"C6: every cell must be a guarded (violating) cell");
				// candOut = outputClean + ownGrain; ownGrain = receivedY - cleanY = 0 here.
				const TdV2Plane candOut = r.outputClean;
				const double fused = Rmse(candOut, f.receivedY);
				Assert::IsTrue(fused > 0.25 * cs.sigma, Fmt("C6 non-vacuity: fusion changed the picture by only %.4f codes", fused).c_str());

				const double dMeas = MeasureBandBias(f.grain);
				const double bar = kRetentionStd * (1.0 - dMeas) - kFp64RoundTol;
				const RetentionField rf = MeasureRetention(f.receivedY, candOut, r.outputY, f.cellsW, f.cellsH, f.cellPx);
				double worst = 1e9;
				double worstNoGuard = 1e9;
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					worst = (std::min)(worst, rf.rho[ci]);
					worstNoGuard = (std::min)(worstNoGuard, rf.rhoNoGuard[ci]);
				}
				Fmt("C6 sigma %.1f (%.0f-bit): d_meas %.5f (spec H(H) bias %.4f, logged only)", cs.sigma, cs.bits, dMeas,
					SpecIdempotenceBias(f.grain));
				// Negative control (Rule 3): with the add-back removed the measurement must see the loss.
				Assert::IsTrue(worstNoGuard < bar,
					Fmt("C6 negative control: no add-back retention %.4f must be below the bar %.4f", worstNoGuard, bar).c_str());
				Assert::IsTrue(worst >= bar,
					Fmt("C6 sigma %.1f: worst guarded-cell retention %.4f < 0.98 * (1 - d_meas) = %.4f (linear law under-restores)",
						cs.sigma, worst, bar).c_str());

				// GPU parity on WARP (existing derived bound).
				GpuEng g(ctx.gpu, cfg);
				StandInRegistry gsi;
				const GpuProcessResult gr = RunGpu(ctx, g, in, &gsi);
				Assert::AreEqual(r.guardViolationCells, gr.guardViolationCells, L"C6: guard cell count CPU vs GPU");
				const double par = MaxAbsDiff(r.outputY, gr.outputY);
				Assert::IsTrue(par <= kGpuCpuParityTol * DepthScale(cs.bits),
					Fmt("C6: GPU vs CPU outputY %.6f > parity bound %.6f", par, kGpuCpuParityTol * DepthScale(cs.bits)).c_str());
			}
			ctx.AssertCleanLog("Ptd_C6_DecorrelatedGrainRetentionMeetsGuardBarCpuAndWarp");
		}

		// =========================================================================
		// C7: an isolated violating cell keeps >= 0.98 retention; ring cells monotone and never above the input;
		// applied fraction field keeps the bilinear slope bound (block path negative control); ring deviation invisible.
		// RED at c9a7edae8: the bilinear tent gives the isolated cell mean (3/4)^2 = 0.5625 of its fraction.
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Ptd_C7_IsolatedViolatingCellKeepsRetentionRingMonotoneSeamFreeAndInvisible)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ptd_C7_IsolatedViolatingCellKeepsRetentionRingMonotoneSeamFreeAndInvisible)
		{
			WarpCtx ctx;
			ctx.AssertReady();
			const int cellsW = 6;
			const int cellsH = 6;
			const int vcx = 2;
			const int vcy = 2;
			const double sigma = 4.0;
			DecorrelatedFixture f = MakeDecorrelatedFixture(cellsW, cellsH, sigma, 10, 7100u);
			// Only cell (2, 2) reports leaked grain: with ownGrain == 0 every other cell is skipped by the guard.
			const size_t vIdx = static_cast<size_t>(vcy) * cellsW + vcx;
			std::fill(f.retainedGrainVar.begin(), f.retainedGrainVar.end(), 0.0);
			f.retainedGrainVar[vIdx] = 2.0 * sigma * sigma;
			const FrameProcessInput in = MakeDecorrelatedInput(f, 10);

			const Config cfg = DecorrelatedConfig(10, true);
			TdV2ReferenceEngine cpu(cfg);
			StandInRegistry si;
			const FrameProcessResult r = cpu.ProcessFrame(in, &si);
			Fmt("C7: refs %.0f, guard cells %.0f, fused RMSE %.4f", static_cast<double>(r.activeRefCount),
				static_cast<double>(r.guardViolationCells), Rmse(r.outputClean, f.receivedY));
			Assert::AreEqual(static_cast<size_t>(1), r.guardViolationCells, L"C7: exactly the isolated cell must violate");
			const TdV2Plane candOut = r.outputClean;
			const double dMeas = MeasureBandBias(f.grain);
			const double bar = kRetentionStd * (1.0 - dMeas) - kFp64RoundTol;
			const RetentionField rf = MeasureRetention(f.receivedY, candOut, r.outputY, cellsW, cellsH, f.cellPx);

			// Ring cells: never above the input (+ measurement bias) and never below their no-add-back value (monotone).
			for (int dy = -1; dy <= 1; ++dy)
			{
				for (int dx = -1; dx <= 1; ++dx)
				{
					if (dx == 0 && dy == 0)
						continue;
					const size_t ci = static_cast<size_t>(vcy + dy) * cellsW + (vcx + dx);
					Assert::IsTrue(rf.rho[ci] <= 1.0 + dMeas + kFp64RoundTol,
						Fmt("C7 ring cell (%.0f,%.0f): retention %.4f above the input (1 + d_meas)", vcx + dx, vcy + dy, rf.rho[ci]).c_str());
					Assert::IsTrue(rf.rho[ci] >= rf.rhoNoGuard[ci],
						Fmt("C7 ring cell: retention %.4f below its no-add-back value %.4f", rf.rho[ci], rf.rhoNoGuard[ci]).c_str());
				}
			}

			// Seam: per-pixel applied fraction f(p) = (outputY - candOut) / (inH - outH) (production bands).
			const ActiveRect full = ActiveRect::Full(f.w, f.h);
			const ThreeBandPlanes inB = DecomposeActiveBands(f.receivedY, full, nullptr);
			const ThreeBandPlanes outB = DecomposeActiveBands(candOut, full, nullptr);
			auto fractionSlope = [&](const TdV2Plane& outY, double& fMin, double& fMax) -> double
			{
				TdV2Plane frac(f.w, f.h, std::numeric_limits<double>::quiet_NaN());
				fMin = 1e9;
				fMax = -1e9;
				for (size_t i = 0; i < frac.v.size(); ++i)
				{
					const double op = inB.H.v[i] - outB.H.v[i];
					if (std::fabs(op) > 1e-6)
					{
						frac.v[i] = (outY.v[i] - candOut.v[i]) / op;
						fMin = (std::min)(fMin, frac.v[i]);
						fMax = (std::max)(fMax, frac.v[i]);
					}
				}
				double g = 0.0;
				for (int y = 0; y < f.h; ++y)
				{
					for (int x = 0; x + 1 < f.w; ++x)
					{
						if (std::isfinite(frac.at(x, y)) && std::isfinite(frac.at(x + 1, y)))
							g = (std::max)(g, std::fabs(frac.at(x + 1, y) - frac.at(x, y)));
					}
				}
				for (int y = 0; y + 1 < f.h; ++y)
				{
					for (int x = 0; x < f.w; ++x)
					{
						if (std::isfinite(frac.at(x, y)) && std::isfinite(frac.at(x, y + 1)))
							g = (std::max)(g, std::fabs(frac.at(x, y + 1) - frac.at(x, y)));
					}
				}
				return g;
			};
			double fMin = 0.0;
			double fMax = 0.0;
			const double slope = fractionSlope(r.outputY, fMin, fMax);
			// Bilinear slope bound: |grad| <= (max cell fraction - min cell fraction) / cellPx, times (1 + 1e-9) for FP64.
			const double slopeBound = (fMax - (std::min)(0.0, fMin)) / static_cast<double>(f.cellPx) * (1.0 + 1e-9);
			Assert::IsTrue(fMax > 0.0, L"C7 engagement: the applied fraction field must be non-zero");
			Assert::IsTrue(slope <= slopeBound, Fmt("C7 seam: max fraction step %.6f > bilinear bound %.6f", slope, slopeBound).c_str());
			{
				// Negative control: the block (non-smooth) path on the same input steps by the whole fraction at the cell edge.
				TdV2ReferenceEngine blockEng(DecorrelatedConfig(10, false));
				const FrameProcessResult rb = blockEng.ProcessFrame(in, nullptr);
				double bMin = 0.0;
				double bMax = 0.0;
				const double blockSlope = fractionSlope(rb.outputY, bMin, bMax);
				Assert::IsTrue(blockSlope > slopeBound,
					Fmt("C7 seam negative control: block path step %.6f must exceed the bound %.6f", blockSlope, slopeBound).c_str());
			}

			// Owner before/after visibility of the ring deviation: "before" = the pre-fix smooth law (bilinear tent of the
			// isolated cell's own fraction, production SpatialBilinearWeight) on the same operands; "after" = production.
			{
				std::vector<double> cellFrac(static_cast<size_t>(cellsW * cellsH), 0.0);
				const int cxPx = vcx * f.cellPx + f.cellPx / 2;
				const int cyPx = vcy * f.cellPx + f.cellPx / 2;
				double fCell = 0.0;
				int nC = 0;
				for (int y = cyPx - 1; y <= cyPx; ++y)
				{
					for (int x = cxPx - 1; x <= cxPx; ++x)
					{
						const size_t i = static_cast<size_t>(y) * f.w + x;
						const double op = inB.H.v[i] - outB.H.v[i];
						if (std::fabs(op) > 1e-6)
						{
							fCell += (r.outputY.v[i] - candOut.v[i]) / op;
							++nC;
						}
					}
				}
				Assert::IsTrue(nC > 0, L"C7 visibility: no measurable centre fraction");
				cellFrac[vIdx] = fCell / static_cast<double>(nC);
				TdV2Plane before = candOut;
				for (int y = 0; y < f.h; ++y)
				{
					for (int x = 0; x < f.w; ++x)
					{
						const double fr = SpatialBilinearWeight(cellFrac.data(), cellsW, cellsH, x, y, f.cellPx);
						before.at(x, y) += fr * (inB.H.at(x, y) - outB.H.at(x, y));
					}
				}
				using namespace VpvTestSupport::GrainVisibility;
				// Negative control: a 1.5x grain gain on the same picture must be visible at the same distances (PQ leg, R3 s9).
				const TdV2Plane loud = Add(f.receivedY, f.grain, 0.5);
				const DualTransferResult uhd = PooledDeltaEBoth(r.outputY.v, before.v, f.w, f.h, kUhdLines, kUhdHeights);
				const DualTransferResult hd = PooledDeltaEBoth(r.outputY.v, before.v, f.w, f.h, kHdLines, kHdHeights);
				const DualTransferResult ctlU = PooledDeltaEBoth(loud.v, f.receivedY.v, f.w, f.h, kUhdLines, kUhdHeights);
				const DualTransferResult ctlH = PooledDeltaEBoth(loud.v, f.receivedY.v, f.w, f.h, kHdLines, kHdHeights);
				for (Transfer t : { Transfer::SdrBt1886_100, Transfer::PqHdr1000 })
				{
					const bool sdr = t == Transfer::SdrBt1886_100;
					const VisibilityResult& oU = sdr ? uhd.sdr : uhd.pq;
					const VisibilityResult& oH = sdr ? hd.sdr : hd.pq;
					const VisibilityResult& cU = sdr ? ctlU.sdr : ctlU.pq;
					const VisibilityResult& cH = sdr ? ctlH.sdr : ctlH.pq;
					Logger::WriteMessage(TransferName(t));
					Fmt("C7 ring visibility p99 dE ITP: 4K@1.5H %.4f, HD@3H %.4f; 1.5x grain control %.4f / %.4f",
						oU.p99, oH.p99, cU.p99, cH.p99);
				}
				// Train review R3 s9: PQ discriminates at both distances; SDR dE <= PQ dE; SDR's own output p99 < 1 JND.
				// No +10 % bound image in this test (the output is compared with the pre-fix law).
				SdrPqVisibilityGate visGate;
				visGate.Add(0, "4K@1.5H", uhd, ctlU, nullptr);
				visGate.Add(1, "HD@3H", hd, ctlH, nullptr);
				Logger::WriteMessage(visGate.SdrControlInfo("C7").c_str());
				const std::string discFail = visGate.DiscriminationFailure("C7");
				if (!discFail.empty())
					Assert::Fail(W(discFail).c_str());
				const std::string domFail = visGate.DominanceFailure("C7");
				Assert::IsTrue(domFail.empty(), W(domFail).c_str());
				const std::string sdrFail = visGate.SdrBoundFailure("C7");
				Assert::IsTrue(sdrFail.empty(), W(sdrFail).c_str());
				for (Transfer t : { Transfer::SdrBt1886_100, Transfer::PqHdr1000 })
				{
					const bool sdr = t == Transfer::SdrBt1886_100;
					const double pU = sdr ? uhd.sdr.p99 : uhd.pq.p99;
					const double pH = sdr ? hd.sdr.p99 : hd.pq.p99;
					Assert::IsTrue(pU < kOneJndDeltaEItp && pH < kOneJndDeltaEItp, L"C7: ring deviation visible (p99 >= 1 JND)");
				}
			}

			// The isolated violating cell itself (the defect; asserted last so the controls above report first).
			Assert::IsTrue(rf.rho[vIdx] >= bar,
				Fmt("C7 isolated cell: retention %.4f < 0.98 * (1 - d_meas) = %.4f (bilinear tent dilutes it)", rf.rho[vIdx], bar).c_str());

			// GPU parity on WARP.
			{
				GpuEng g(ctx.gpu, cfg);
				const GpuProcessResult gr = RunGpu(ctx, g, in, nullptr);
				Assert::AreEqual(r.guardViolationCells, gr.guardViolationCells, L"C7: guard cell count CPU vs GPU");
				const double par = MaxAbsDiff(r.outputY, gr.outputY);
				Assert::IsTrue(par <= kGpuCpuParityTol, Fmt("C7: GPU vs CPU outputY %.6f > %.6f", par, kGpuCpuParityTol).c_str());
			}
			ctx.AssertCleanLog("Ptd_C7_IsolatedViolatingCellKeepsRetentionRingMonotoneSeamFreeAndInvisible");
		}

		// =========================================================================
		// P-TD2 D2-C7moving (ptd-spec C7 red contract, moving-object-on-static-background variant).
		// Fixture: the C6/C7 decorrelated split fixture (smooth wall + white grain G, refs with independent 0.6 sigma grain,
		// A2 estimator) plus ONE textured object centred on cell (2, 2) that moves +d px/frame horizontally; the background
		// is static (Still vectors). Only the object cell reports leaked grain, so it is the only guarded cell.
		//   d = 0.8 * kStillObjectSpeedPx (0.2 px/f): below the quarter-pel speed where every band gate is 1
		//   (TdV2ReferenceEngine.h kStillObjectSpeedPx; the H gate fades over [0.25, 1.0] px/f). Above it the H band of
		//   the object is not blended, so there is no fine-band repair for the guard to protect: the case where the guard
		//   matters is exactly the slow object. Object texture: period 24 px (H-band response of x - G(1 px) x at that
		//   period is 1 - exp(-2 pi^2 / 24^2) ~ 3.4 %, so the object's H band is mostly grain), raised-cosine window r 10 px.
		// Asserts (same bars as C7): isolated object cell retention >= 0.98 (1 - d_meas) (RED at c9a7edae8: bilinear tent);
		// ring cells <= 1 + d_meas and >= their no-add-back value; GPU vs CPU parity (kGpuCpuParityTol).
		// Engagement (fail closed): K = 2, exactly one guarded cell, the no-add-back retention of the object cell is below
		// the bar (a real violation), and the object's motion is USED: the fused low band of the object cell tracks the
		// current object better than the same frame with the object's vectors zeroed (negative control: wrong motion).
		// The ring visibility measurement is not repeated: it depends only on the add-back field (Ptd_C7 above).
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Ptd2_C7m_MovingObjectViolatingCellKeepsRetentionOnStaticBackground)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ptd2_C7m_MovingObjectViolatingCellKeepsRetentionOnStaticBackground)
		{
			WarpCtx ctx;
			ctx.AssertReady();
			const int cellsW = 6;
			const int cellsH = 6;
			const int vcx = 2;
			const int vcy = 2;
			const double sigma = 4.0;
			const int bits = 10;
			const double d = 0.8 * kStillObjectSpeedPx;
			DecorrelatedFixture f = MakeDecorrelatedFixture(cellsW, cellsH, sigma, bits, 7300u);
			const size_t vIdx = static_cast<size_t>(vcy) * cellsW + vcx;
			const double objCx = (static_cast<double>(vcx) + 0.5) * f.cellPx;
			const double objCy = (static_cast<double>(vcy) + 0.5) * f.cellPx;
			constexpr double kObjR = 10.0;
			constexpr double kObjAmp = 48.0;
			constexpr double kObjPeriod = 24.0;
			auto objectAt = [&](double x, double y, double ox) -> double
			{
				const double dx = x - (objCx + ox);
				const double dy = y - objCy;
				const double r = std::sqrt(dx * dx + dy * dy);
				if (r >= kObjR)
					return 0.0;
				const double win = 0.5 * (1.0 + std::cos(kPi * r / kObjR));
				return kObjAmp * win * std::sin(2.0 * kPi * dx / kObjPeriod + 0.4) * std::cos(2.0 * kPi * dy / kObjPeriod);
			};
			auto withObject = [&](const TdV2Plane& base, double ox) -> TdV2Plane
			{
				TdV2Plane p = base;
				for (int y = 0; y < p.h; ++y)
				{
					for (int x = 0; x < p.w; ++x)
						p.at(x, y) += objectAt(static_cast<double>(x), static_cast<double>(y), ox);
				}
				return p;
			};
			// prev(x) = cur(x + d) -> prev vector -d; next(x) = cur(x - d) -> next vector +d (same sign convention as the
			// pan fixtures: prev rendered at offset 0, cur at +pan, prevMf = -pan).
			const TdV2Plane sceneCur = withObject(f.scene, 0.0);
			f.receivedY = withObject(f.receivedY, 0.0);
			f.prevRef = withObject(f.prevRef, -d);
			f.nextRef = withObject(f.nextRef, +d);
			std::fill(f.retainedGrainVar.begin(), f.retainedGrainVar.end(), 0.0);
			f.retainedGrainVar[vIdx] = 2.0 * sigma * sigma;
			CellMotionField prevMf = f.still;
			CellMotionField nextMf = f.still;
			prevMf.vx[vIdx] = -d;
			prevMf.cls[vIdx] = RegionMotionClass::Object;
			nextMf.vx[vIdx] = +d;
			nextMf.cls[vIdx] = RegionMotionClass::Object;
			FrameProcessInput in = MakeDecorrelatedInput(f, bits);
			in.prevPeak.motion = &prevMf;
			in.nextPeak.motion = &nextMf;

			const Config cfg = DecorrelatedConfig(bits, true);
			TdV2ReferenceEngine cpu(cfg);
			const FrameProcessResult r = cpu.ProcessFrame(in, nullptr);
			Assert::AreEqual(static_cast<size_t>(2), r.activeRefCount, L"C7m engagement: both moving-object refs must be active");
			Assert::AreEqual(static_cast<size_t>(1), r.guardViolationCells, L"C7m engagement: exactly the object cell must violate");
			const TdV2Plane candOut = r.outputClean;
			const double dMeas = MeasureBandBias(f.grain);
			const double bar = kRetentionStd * (1.0 - dMeas) - kFp64RoundTol;
			const RetentionField rf = MeasureRetention(f.receivedY, candOut, r.outputY, cellsW, cellsH, f.cellPx);
			Assert::IsTrue(rf.rhoNoGuard[vIdx] < bar,
				Fmt("C7m engagement: object cell no-add-back retention %.4f must be below the bar %.4f", rf.rhoNoGuard[vIdx], bar).c_str());

			// Motion engagement: low-band error of the fused object cell vs the true current object, with and without the
			// object's vectors (negative control: zeroed vectors, Still class -> 0.2 px misregistration of the texture).
			const ActiveRect full = ActiveRect::Full(f.w, f.h);
			auto objectCellLowBandRmse = [&](const TdV2Plane& out) -> double
			{
				const ThreeBandPlanes ob = DecomposeActiveBands(out, full, nullptr);
				const ThreeBandPlanes tb = DecomposeActiveBands(sceneCur, full, nullptr);
				return std::sqrt(CellMeanSquare(Sub(ob.L, tb.L), vcx, vcy, f.cellPx));
			};
			// Motion engagement: measure on a one-sided ref (nextPeak cleared) so +/-d 1st-order misregistration cannot
			// symmetrically cancel below the grain floor; zeroed vectors (Still) must yield strictly higher low-band RMSE.
			FrameProcessInput inOne = in;
			inOne.nextPeak = {};
			FrameProcessInput inOneZero = inOne;
			inOneZero.prevPeak.motion = &f.still;
			TdV2ReferenceEngine cpuOneWith(cfg);
			TdV2ReferenceEngine cpuOneZero(cfg);
			const FrameProcessResult rOne = cpuOneWith.ProcessFrame(inOne, nullptr);
			const FrameProcessResult rzOne = cpuOneZero.ProcessFrame(inOneZero, nullptr);
			const double lowWith = objectCellLowBandRmse(rOne.outputClean);
			const double lowZero = objectCellLowBandRmse(rzOne.outputClean);
			Assert::IsTrue(lowWith < lowZero,
				Fmt("C7m engagement: object motion unused (one-sided low-band RMSE with vectors %.4f >= zeroed vectors %.4f)", lowWith, lowZero).c_str());

			// Ring cells (static background): never above the input, never below their no-add-back value.
			for (int dy = -1; dy <= 1; ++dy)
			{
				for (int dx = -1; dx <= 1; ++dx)
				{
					if (dx == 0 && dy == 0)
						continue;
					const size_t ci = static_cast<size_t>(vcy + dy) * cellsW + (vcx + dx);
					Assert::IsTrue(rf.rho[ci] <= 1.0 + dMeas + kFp64RoundTol,
						Fmt("C7m ring cell (%.0f,%.0f): retention %.4f above the input (1 + d_meas)", vcx + dx, vcy + dy, rf.rho[ci]).c_str());
					Assert::IsTrue(rf.rho[ci] >= rf.rhoNoGuard[ci],
						Fmt("C7m ring cell: retention %.4f below its no-add-back value %.4f", rf.rho[ci], rf.rhoNoGuard[ci]).c_str());
				}
			}

			// The moving object cell itself (the defect).
			Assert::IsTrue(rf.rho[vIdx] >= bar,
				Fmt("C7m moving object cell: retention %.4f < 0.98 * (1 - d_meas) = %.4f (bilinear tent dilutes it)", rf.rho[vIdx], bar).c_str());

			// GPU parity on WARP.
			{
				GpuEng g(ctx.gpu, cfg);
				const GpuProcessResult gr = RunGpu(ctx, g, in, nullptr);
				Assert::AreEqual(r.guardViolationCells, gr.guardViolationCells, L"C7m: guard cell count CPU vs GPU");
				const double par = MaxAbsDiff(r.outputY, gr.outputY);
				Assert::IsTrue(par <= kGpuCpuParityTol, Fmt("C7m: GPU vs CPU outputY %.6f > %.6f", par, kGpuCpuParityTol).c_str());
			}
			ctx.AssertCleanLog("Ptd2_C7m_MovingObjectViolatingCellKeepsRetentionOnStaticBackground");
		}

		// =========================================================================
		// P-TD2 D2-counter (OD-10): chroma guardViolationCells = number of UNIQUE luma-grid cells where Cb OR Cr violated
		// (CPU since 265b1daef; GPU from the per-cell Cb/Cr guard flags). Independent oracle, counted by brute force in
		// the test: the per-cell, per-channel guard flag F_X(c) is MEASURED one cell at a time (a fixture whose only
		// grained cell is c on channel X; the engine's count on it is that cell's flag, 0 or 1, where unique-vs-sum
		// semantics cannot differ). The joint fixture's count must equal sum_c (F_Cb(c) | F_Cr(c)), computed here.
		// Note: the per-cell guard flags (guard_cell .y / .w) are not exported by any public API (ChromaGpuOutput only
		// carries the counts), hence flags measured through isolated-cell runs instead of a texture readback.
		// Fixture (same construction as the P6 counter oracle, TdV2P6OracleTests.cpp on claude/p6-td-tests): smooth
		// zero-motion references; a grained cell has leaked + coded grain in clean (5 + 5) and own grain in received (3)
		// with retainedGrainVar 25, so the guard target equals its input fine energy and any repair removing more than
		// ~2.4 % of the clean H amplitude violates (kMinVarianceRetention 0.9604); ungrained cells have received == clean
		// == the references and retainedGrainVar 0, which the guard skips. explicitFocusChangeCells all-zero removes the
		// cross-channel focus veto so channels are independent. Cb set A (4 cells), Cr set B (3 cells), overlap 2.
		// Negative controls: (i) Cr-only joint fixture: count == sum_c F_Cr(c) > 0 (a counter reading only the Cb flag
		// gives 0); (ii) the old per-channel sum differs from the joint count (fail closed: the measured flags must overlap).
		// Bar: integer equality.
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Ptd2_D2_ChromaGuardCounterEqualsBruteForceUniqueCellUnionCpuAndWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ptd2_D2_ChromaGuardCounterEqualsBruteForceUniqueCellUnionCpuAndWarp)
		{
			WarpCtx ctx;
			ctx.AssertReady();
			const int lumaW = 96;
			const int lumaH = 96;
			const int cellPx = kCanonicalBlockPx;
			const int cw = lumaW / cellPx;
			const int ch = lumaH / cellPx;
			const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
			std::vector<uint8_t> setA(nCells, 0u);
			std::vector<uint8_t> setB(nCells, 0u);
			const int aCells[4][2] = { { 1, 1 }, { 4, 1 }, { 1, 4 }, { 4, 4 } };
			const int bCells[3][2] = { { 4, 1 }, { 4, 4 }, { 2, 3 } };
			for (const auto& c : aCells)
				setA[static_cast<size_t>(c[1] * cw + c[0])] = 1u;
			for (const auto& c : bCells)
				setB[static_cast<size_t>(c[1] * cw + c[0])] = 1u;

			TdV2Plane smoothCb(lumaW, lumaH, 0.0);
			TdV2Plane smoothCr(lumaW, lumaH, 0.0);
			for (int y = 0; y < lumaH; ++y)
			{
				for (int x = 0; x < lumaW; ++x)
				{
					smoothCb.at(x, y) = 505.0 + 0.30 * x + 0.20 * y;
					smoothCr.at(x, y) = 515.0 - 0.25 * x + 0.15 * y;
				}
			}
			const CellMotionField zeroMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
			const std::vector<uint8_t> noFocusChange(nCells, 0u);
			const std::vector<uint8_t> none(nCells, 0u);

			// Full-plane grain fields drawn once per channel, so a cell's grain is the SAME in its one-cell run and in the
			// joint run (the measured flag is taken on the same grain pixels as the joint fixture).
			struct GrainFields
			{
				TdV2Plane leakCode;
				TdV2Plane own;
			};
			auto makeGrain = [&](uint32_t seed) -> GrainFields
			{
				GrainFields gf{ TdV2Plane(lumaW, lumaH, 0.0), TdV2Plane(lumaW, lumaH, 0.0) };
				std::mt19937 rng(seed);
				std::normal_distribution<double> leak(0.0, 5.0);
				std::normal_distribution<double> code(0.0, 5.0);
				std::normal_distribution<double> own(0.0, 3.0);
				for (size_t i = 0; i < gf.own.v.size(); ++i)
				{
					gf.leakCode.v[i] = leak(rng) + code(rng);
					gf.own.v[i] = own(rng);
				}
				return gf;
			};
			const GrainFields grainCb = makeGrain(41100u);
			const GrainFields grainCr = makeGrain(41200u);

			auto grainify = [&](const TdV2Plane& base, const std::vector<uint8_t>& set, const GrainFields& gf,
			                    TdV2Plane& clean, TdV2Plane& rec, std::vector<double>& retained)
			{
				clean = base;
				rec = base;
				retained.assign(nCells, 0.0);
				for (int y = 0; y < lumaH; ++y)
				{
					for (int x = 0; x < lumaW; ++x)
					{
						const size_t ci = static_cast<size_t>((y / cellPx) * cw + (x / cellPx));
						if (set[ci] == 0u)
							continue;
						clean.at(x, y) = base.at(x, y) + gf.leakCode.at(x, y);
						rec.at(x, y) = clean.at(x, y) + gf.own.at(x, y);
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

			struct Counts
			{
				size_t cpu = 0;
				size_t gpu = 0;
			};
			auto runBoth = [&](const std::vector<uint8_t>& cbSet, const std::vector<uint8_t>& crSet, uint64_t seq) -> Counts
			{
				ChromaProcessInput in{};
				in.seq = seq;
				in.deliveredFormat = DeliveredChromaFormat::Yuv444;
				in.codedSubsampling = ChromaSubsampling::Yuv444;
				in.siting = SitingSpec::Left();
				in.lumaW = lumaW;
				in.lumaH = lumaH;
				in.activeRect = ActiveRect::Full(lumaW, lumaH);
				grainify(smoothCb, cbSet, grainCb, in.cleanCb, in.receivedCb, in.retainedGrainVarCb);
				grainify(smoothCr, crSet, grainCr, in.cleanCr, in.receivedCr, in.retainedGrainVarCr);
				in.hasCleanSplit = true;
				in.prevPeak = { &smoothCb, &smoothCr, &zeroMf, false };
				in.nextPeak = { &smoothCb, &smoothCr, &zeroMf, false };
				in.hasStepPrior = true;
				in.estimatedStepDelta = 24.0;
				in.explicitFocusChangeCells = &noFocusChange;
				TdV2ChromaEngine cpu(cfg);
				const ChromaProcessResult cRes = cpu.ProcessFrame(in, nullptr);
				ChromaGpuEng g(ctx.gpu, cfg);
				const ChromaGpuProcessResult gRes = g.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
				Assert::IsTrue(gRes.succeeded, W("GPU ProcessChromaPlanes failed: " + gRes.lastError).c_str());
				Assert::AreEqual(static_cast<size_t>(2), cRes.activeRefCount, L"D2-counter: CPU K must be 2");
				Assert::AreEqual(static_cast<size_t>(2), gRes.activeRefCount, L"D2-counter: GPU K must be 2");
				Counts c;
				c.cpu = cRes.guardViolationCells;
				c.gpu = gRes.guardViolationCells;
				return c;
			};

			// Brute force: measure every cell's per-channel flag on CPU and GPU. Cells outside a channel's set carry no
			// grain on that channel in the joint fixture either; the all-clean run shows their flag is 0.
			const Counts clean = runBoth(none, none, 4100u);
			Assert::AreEqual(static_cast<size_t>(0), clean.cpu, L"D2-counter: no grained cell -> CPU count 0");
			Assert::AreEqual(static_cast<size_t>(0), clean.gpu, L"D2-counter: no grained cell -> GPU count 0");
			std::vector<uint8_t> fCbCpu(nCells, 0u), fCrCpu(nCells, 0u), fCbGpu(nCells, 0u), fCrGpu(nCells, 0u);
			uint64_t seq = 4101u;
			for (size_t ci = 0; ci < nCells; ++ci)
			{
				std::vector<uint8_t> one(nCells, 0u);
				one[ci] = 1u;
				if (setA[ci] != 0u)
				{
					const Counts c = runBoth(one, none, seq++);
					Assert::IsTrue(c.cpu <= 1u && c.gpu <= 1u, L"D2-counter: a one-cell fixture must count 0 or 1");
					fCbCpu[ci] = static_cast<uint8_t>(c.cpu);
					fCbGpu[ci] = static_cast<uint8_t>(c.gpu);
				}
				if (setB[ci] != 0u)
				{
					const Counts c = runBoth(none, one, seq++);
					Assert::IsTrue(c.cpu <= 1u && c.gpu <= 1u, L"D2-counter: a one-cell fixture must count 0 or 1");
					fCrCpu[ci] = static_cast<uint8_t>(c.cpu);
					fCrGpu[ci] = static_cast<uint8_t>(c.gpu);
				}
			}
			size_t unionCpu = 0, unionGpu = 0, sumCbCpu = 0, sumCrCpu = 0, sumCrGpu = 0, bothCpu = 0;
			for (size_t ci = 0; ci < nCells; ++ci)
			{
				unionCpu += static_cast<size_t>(fCbCpu[ci] | fCrCpu[ci]);
				unionGpu += static_cast<size_t>(fCbGpu[ci] | fCrGpu[ci]);
				sumCbCpu += fCbCpu[ci];
				sumCrCpu += fCrCpu[ci];
				sumCrGpu += fCrGpu[ci];
				bothCpu += static_cast<size_t>(fCbCpu[ci] & fCrCpu[ci]);
			}
			Fmt("D2-counter brute force: CPU union %.0f (Cb %.0f, Cr %.0f, both %.0f)", static_cast<double>(unionCpu),
				static_cast<double>(sumCbCpu), static_cast<double>(sumCrCpu), static_cast<double>(bothCpu));
			// Engagement (fail closed): flags measured on both channels, overlapping at least once.
			Assert::IsTrue(sumCbCpu > 0u && sumCrCpu > 0u && sumCrGpu > 0u, L"D2-counter engagement: no measured Cb/Cr guard flags");
			Assert::IsTrue(bothCpu > 0u, L"D2-counter engagement: measured Cb and Cr flags must overlap (else union == sum)");

			// The oracle comparison: engine joint count == brute-force unique-cell union.
			const Counts joint = runBoth(setA, setB, 4190u);
			Assert::AreEqual(unionCpu, joint.cpu, L"D2-counter: CPU joint count must equal the brute-force unique-cell union");
			Assert::AreEqual(unionGpu, joint.gpu, L"D2-counter: GPU joint count must equal the brute-force unique-cell union");
			// Negative control (ii): the old per-channel semantic gives a different number on this fixture.
			Assert::AreNotEqual(sumCbCpu + sumCrCpu, joint.cpu, L"D2-counter negative control: per-channel sum must differ");

			// Negative control (i): only Cr violates -> count == brute-force Cr flags (> 0); a Cb-only reader gives 0.
			const Counts crOnly = runBoth(none, setB, 4191u);
			Assert::AreEqual(sumCrCpu, crOnly.cpu, L"D2-counter Cr-only: CPU count must equal the measured Cr flags");
			Assert::AreEqual(sumCrGpu, crOnly.gpu, L"D2-counter Cr-only: GPU count must equal the measured Cr flags");
			ctx.AssertCleanLog("Ptd2_D2_ChromaGuardCounterEqualsBruteForceUniqueCellUnionCpuAndWarp");
		}

		// =========================================================================
		// C8: no split -> no carry, anchor or bank writes; frame t+1 carries no foreign grain G_t. CPU + WARP.
		// RED at c9a7edae8: curClean = receivedY (grain included) seeds carry/anchor and feeds frame t+1.
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Ptd_C8_NoSplitWritesNoCarryOrBankAndCarriesNoForeignGrain)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ptd_C8_NoSplitWritesNoCarryOrBankAndCarriesNoForeignGrain)
		{
			WarpCtx ctx;
			ctx.AssertReady();
			const int w = 64;
			const int h = 64;
			const int cw = w / kCanonicalBlockPx;
			const int ch = h / kCanonicalBlockPx;
			const ActiveRect full = ActiveRect::Full(w, h);
			const TdV2Plane scene = TexturedScene(w, h, 1.0);
			const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			TdV2Plane grain[3];
			TdV2Plane coding[3];
			for (int t = 0; t < 3; ++t)
			{
				grain[t] = WhiteGrain(w, h, 4.0, 8100u + static_cast<uint32_t>(t));
				coding[t] = WhiteGrain(w, h, 6.0, 8200u + static_cast<uint32_t>(t));
			}

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = true;
			cfg.enableAnchoredCarry = true;
			cfg.enableDpbDetailBankV2 = true;
			cfg.enableA2eEmpiricalPrior = false;
			cfg.estimator = VarianceEstimator::A2_RoundingCells;

			auto makeIn = [&](int t, bool split) -> FrameProcessInput
			{
				FrameProcessInput in;
				in.seq = static_cast<uint64_t>(t);
				const TdV2Plane clean = Add(scene, coding[t]);
				in.receivedY = Add(clean, grain[t]);
				in.hasCleanSplit = split;
				if (split)
					in.cleanY = clean;
				in.activeRect = full;
				in.hasStepPrior = true;
				in.estimatedStepDelta = 24.0;
				in.deadZonePhi = kDeadZonePhiInter;
				in.zeroCoeffFraction = 0.35;
				in.carryMotion = still;
				in.hasCarryMotion = true;
				in.hasAnchorComposedMotion = true;
				in.anchorComposedMotion = still;
				in.isConfirmedPeak = (t != 1);
				return in;
			};

			// ---- Control: WITH a split, carry and bank are written and used as before (and carry no foreign grain). ----
			{
				TdV2ReferenceEngine cpu(cfg);
				GpuEng g(ctx.gpu, cfg);
				const FrameProcessInput in0 = makeIn(0, true);
				(void)cpu.ProcessFrame(in0, nullptr);
				(void)RunGpu(ctx, g, in0, nullptr);
				Assert::IsTrue(cpu.HasCarry() && cpu.HasAnchor(), L"C8 control: split frame 0 must seed carry and anchor (CPU)");
				Assert::IsTrue(g.engine.HasCarry(), L"C8 control: split frame 0 must seed carry (GPU)");
				const FrameProcessInput in1 = makeIn(1, true);
				const FrameProcessResult c1 = cpu.ProcessFrame(in1, nullptr);
				const GpuProcessResult g1 = RunGpu(ctx, g, in1, nullptr);
				Assert::IsTrue(c1.carryUsed && c1.activeRefCount >= 1, L"C8 control: split frame 1 must use carry/anchor (CPU)");
				Assert::IsTrue(g1.carryUsed && g1.activeRefCount >= 1, L"C8 control: split frame 1 must use carry/anchor (GPU)");
				const GrainTransferReport rep = EvaluateGrainTransfer(scene.v.data(), grain[1].v.data(), grain[0].v.data(),
					c1.outputY.v.data(), scene.v.size());
				Assert::IsTrue(rep.valid, L"C8 control: grain transfer evaluation must be valid");
				Assert::IsTrue(std::fabs(rep.betaForeign) <= kGrainBarMaxBetaForeign,
					Fmt("C8 control: split carry is grain-free, foreign beta %.4f", rep.betaForeign).c_str());
				Assert::IsTrue(MaxAbsDiff(c1.outputY, g1.outputY) <= kGpuCpuParityTol, L"C8 control: split CPU vs GPU parity");
				// Negative control (Rule 3): the metric must see foreign grain deliberately added to the output.
				const TdV2Plane leaked = Add(c1.outputY, grain[0], 0.5);
				const GrainTransferReport bad = EvaluateGrainTransfer(scene.v.data(), grain[1].v.data(), grain[0].v.data(),
					leaked.v.data(), scene.v.size());
				Assert::IsTrue(bad.valid && bad.betaForeign > kGrainBarMaxBetaForeign,
					Fmt("C8 negative control: 0.5 G_t in the output must exceed the foreign bar (beta %.4f)", bad.betaForeign).c_str());
			}

			// ---- No split: carry, anchor and bank must not be written; frame t+1 holds no G_t. ----
			{
				TdV2ReferenceEngine cpu(cfg);
				GpuEng g(ctx.gpu, cfg);
				for (int t = 0; t < 3; ++t)
				{
					const FrameProcessInput in = makeIn(t, false);
					StandInRegistry csi;
					StandInRegistry gsi;
					const FrameProcessResult cr = cpu.ProcessFrame(in, &csi);
					const GpuProcessResult gr = RunGpu(ctx, g, in, &gsi);
					// Engagement (fail closed): the no-split path really ran, visibly.
					Assert::IsTrue(csi.IsActive(StandInKind::P10gGrainSeparator), L"C8: no-split stand-in must engage (CPU)");
					Assert::IsTrue(gsi.IsActive(StandInKind::P10gGrainSeparator), L"C8: no-split stand-in must engage (GPU)");
					Assert::IsTrue(MaxAbsDiff(cr.outputY, gr.outputY) <= kGpuCpuParityTol,
						Fmt("C8 frame %.0f: CPU vs GPU outputY parity", t).c_str());
					if (t > 0)
					{
						const TdV2Plane clean = Add(scene, coding[t]);
						const GrainTransferReport rep = EvaluateGrainTransfer(clean.v.data(), grain[t].v.data(), grain[t - 1].v.data(),
							cr.outputY.v.data(), clean.v.size());
						Assert::IsTrue(rep.valid, L"C8: grain transfer evaluation must be valid");
						Assert::IsTrue(!cr.carryUsed && !gr.carryUsed,
							Fmt("C8 frame %.0f: a no-split carry/anchor must not exist to be used", t).c_str());
						Assert::IsTrue(std::fabs(rep.betaForeign) <= kGrainBarMaxBetaForeign,
							Fmt("C8 frame %.0f: foreign grain G_(t-1) beta %.4f > bar %.4f", t, rep.betaForeign, kGrainBarMaxBetaForeign).c_str());
					}
					Assert::IsFalse(cpu.HasCarry(), Fmt("C8 frame %.0f: CPU carry written without a split", t).c_str());
					Assert::IsFalse(cpu.HasAnchor(), Fmt("C8 frame %.0f: CPU anchor/bank written without a split", t).c_str());
					Assert::IsFalse(g.engine.HasCarry(), Fmt("C8 frame %.0f: GPU carry written without a split", t).c_str());
				}
			}
			ctx.AssertCleanLog("Ptd_C8_NoSplitWritesNoCarryOrBankAndCarriesNoForeignGrain");
		}

		// =========================================================================
		// C8b (owner O2): no split -> fine band untouched = exactly the per-frame L+M-only result. CPU + WARP.
		// RED at c9a7edae8: the no-split frame repairs the H band (and runs Layer 4).
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Ptd_C8b_NoSplitFrameEqualsLmOnlyResultCpuAndWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ptd_C8b_NoSplitFrameEqualsLmOnlyResultCpuAndWarp)
		{
			WarpCtx ctx;
			ctx.AssertReady();
			const int w = 64;
			const int h = 64;
			const int cw = w / kCanonicalBlockPx;
			const int ch = h / kCanonicalBlockPx;
			const TdV2Plane scene = TexturedScene(w, h, 1.0);
			const TdV2Plane grain = WhiteGrain(w, h, 4.0, 8300u);
			const TdV2Plane coding = WhiteGrain(w, h, 8.0, 8301u);
			const TdV2Plane prevRef = Add(scene, WhiteGrain(w, h, 0.6, 8302u));
			const TdV2Plane nextRef = Add(scene, WhiteGrain(w, h, 0.6, 8303u));
			const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			const TdV2Plane clean = Add(scene, coding);

			for (Preset preset : { Preset::Reference, Preset::RealTime })
			{
				Config cfg = MakePreset(preset, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;
				cfg.enableA2eEmpiricalPrior = false;
				Config cfgLm = cfg;
				cfgLm.realTimeLmOnly = true;

				for (bool split : { true, false })
				{
					FrameProcessInput in;
					in.seq = 3;
					in.receivedY = Add(clean, grain);
					in.hasCleanSplit = split;
					if (split)
						in.cleanY = clean;
					in.activeRect = ActiveRect::Full(w, h);
					in.hasStepPrior = true;
					in.estimatedStepDelta = 24.0;
					in.deadZonePhi = kDeadZonePhiInter;
					in.zeroCoeffFraction = 0.35;
					in.prevPeak = { &prevRef, &still, false };
					in.nextPeak = { &nextRef, &still, false };

					TdV2ReferenceEngine cpuDef(cfg);
					TdV2ReferenceEngine cpuLm(cfgLm);
					const FrameProcessResult rDef = cpuDef.ProcessFrame(in, nullptr);
					const FrameProcessResult rLm = cpuLm.ProcessFrame(in, nullptr);
					GpuEng gDef(ctx.gpu, cfg);
					GpuEng gLm(ctx.gpu, cfgLm);
					const GpuProcessResult grDef = RunGpu(ctx, gDef, in, nullptr);
					const GpuProcessResult grLm = RunGpu(ctx, gLm, in, nullptr);
					const char* tag = preset == Preset::Reference ? "Reference" : "RealTime";

					// Engagement: both engines really repaired the frame (L+M at least) and fused both refs.
					Assert::AreEqual(static_cast<size_t>(2), rDef.activeRefCount, L"C8b: both refs must be fused");
					const double lmRepair = Rmse(rLm.outputY, in.receivedY);
					Assert::IsTrue(lmRepair > 0.5, Fmt("C8b non-vacuity: L+M-only repair only %.4f codes", lmRepair).c_str());
					const double diffCpu = MaxAbsDiff(rDef.outputY, rLm.outputY);
					const double diffGpu = MaxAbsDiff(grDef.outputY, grLm.outputY);
					Logger::WriteMessage(tag);
					Fmt("C8b split=%.0f: |default - lmOnly| CPU %.6f GPU %.6f", split ? 1.0 : 0.0, diffCpu, diffGpu);
					{
						// Logged only (spec question): own-grain share kept by the L+M-only result (grain's M-band share is
						// still fused even when H is untouched).
						const TdV2Plane fakeForeign = WhiteGrain(w, h, 1.0, 8399u);
						const GrainTransferReport lmRep = EvaluateGrainTransfer(clean.v.data(), grain.v.data(), fakeForeign.v.data(),
							rLm.outputY.v.data(), clean.v.size());
						Fmt("C8b L+M-only own-grain beta %.4f (vs coded clean), stdRatio %.4f", lmRep.betaOwn, lmRep.stdRatio);
					}
					if (split)
					{
						// Control: with a split the fine band is repaired exactly as before (differs from L+M-only).
						Assert::IsTrue(diffCpu > 0.5, Fmt("C8b control: split frame must still repair H (|diff| %.4f)", diffCpu).c_str());
						Assert::IsTrue(diffGpu > 0.5, Fmt("C8b control: split frame must still repair H on GPU (%.4f)", diffGpu).c_str());
					}
					else
					{
						// Same engine code on the same input: the per-frame L+M-only result is bit-identical on CPU and on GPU.
						Assert::AreEqual(0.0, diffCpu, Fmt("C8b: no-split CPU output differs from L+M-only by %.6f", diffCpu).c_str());
						Assert::AreEqual(0.0, diffGpu, Fmt("C8b: no-split GPU output differs from L+M-only by %.6f", diffGpu).c_str());
						Assert::AreEqual(static_cast<size_t>(0), rDef.guardViolationCells, L"C8b: Layer 4 must be skipped (H untouched)");
					}
					Assert::IsTrue(Rmse(rDef.outputY, grDef.outputY) <= kGpuCpuParityTol, L"C8b: CPU vs GPU parity (default config)");
				}
			}
			ctx.AssertCleanLog("Ptd_C8b_NoSplitFrameEqualsLmOnlyResultCpuAndWarp");
		}

		// =========================================================================
		// C1: K = 1 (anchoredCarryRefIdx == 0), RealTime compact FP32 bands, zero-copy (no tdDeltaTex), smooth guard ON,
		// DPB bank v2 + Kalman + anchored carry: the Kalman update must read the anchor's bands, not P4's scratch.
		// RED at c9a7edae8: P4 writes (candOut, fineDiff) into refBandsMH[0], which the Kalman pass then reads.
		// Control: K = 2 (anchor at idx 1) is green at baseline.
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(Ptd_C1_KalmanBankAtK1NotAliasedByPass4SmoothScratchZeroCopyWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Ptd_C1_KalmanBankAtK1NotAliasedByPass4SmoothScratchZeroCopyWarp)
		{
			WarpCtx ctx;
			ctx.AssertReady();
			const int w = 64;
			const int h = 64;
			const int cw = w / kCanonicalBlockPx;
			const int ch = h / kCanonicalBlockPx;
			const ActiveRect full = ActiveRect::Full(w, h);
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			Assert::IsNotNull(fmtR32, L"R32F unsupported on WARP");

			const TdV2Plane master = TexturedScene(w, h, 1.0);
			const CellMotionField still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			// Frames: 0 confirmed peak (seed bank), 1 valley, 2 confirmed peak (Kalman update), 3 valley (bank-fed output).
			TdV2Plane frames[4];
			frames[0] = Add(master, WhiteGrain(w, h, 0.6, 9100u));
			frames[1] = Add(master, WhiteGrain(w, h, 8.0, 9101u));
			frames[2] = Add(master, WhiteGrain(w, h, 1.5, 9102u));
			frames[3] = Add(master, WhiteGrain(w, h, 8.0, 9103u));
			const TdV2Plane peakRef = Add(master, WhiteGrain(w, h, 0.6, 9104u));

			Config cfg = MakePreset(Preset::RealTime, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = false;
			cfg.enableA2eEmpiricalPrior = false;
			cfg.enableNorm16RealTimeBands = false;
			cfg.enableSmoothLayer4Guard = true;
			cfg.enableAnchoredCarry = true;
			cfg.enableDpbDetailBankV2 = true;
			cfg.enableDpbKalmanAccum = true;
			Assert::IsTrue(cfg.enableSmoothLayer4Guard && !cfg.realTimeLmOnly, L"C1 engagement: smooth Layer-4 guard path");

			for (int refK : { 2, 1 })
			{
				TdV2ReferenceEngine cpu(cfg);
				GpuEng zc(ctx.gpu, cfg);
				GpuEng wrap(ctx.gpu, cfg);
				OwnedTex recTex(ctx.gpu);
				OwnedTex peakTex(ctx.gpu);
				OwnedTex outY(ctx.gpu);
				OwnedTex outClean(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, recTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, peakTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outY.tex, w, h, fmtR32, true, true, true, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outClean.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, peakTex.tex, peakRef));

				for (int t = 0; t < 4; ++t)
				{
					const bool peak = (t == 0 || t == 2);
					const bool withPrev = (refK == 2 && t == 2);
					FrameProcessInput in;
					in.seq = static_cast<uint64_t>(40 + t);
					in.receivedY = frames[t];
					in.hasCleanSplit = true;
					in.cleanY = frames[t];
					in.activeRect = full;
					in.hasStepPrior = true;
					in.estimatedStepDelta = 24.0;
					in.deadZonePhi = kDeadZonePhiInter;
					in.zeroCoeffFraction = 0.35;
					in.isConfirmedPeak = peak;
					in.hasAnchorComposedMotion = true;
					in.anchorComposedMotion = still;
					if (withPrev)
						in.prevPeak = { &peakRef, &still, false };

					const FrameProcessResult cr = cpu.ProcessFrame(in, nullptr);
					const GpuProcessResult wr = RunGpu(ctx, wrap, in, nullptr);

					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, frames[t]));
					GpuFrameInput zi;
					zi.seq = in.seq;
					zi.w = w;
					zi.h = h;
					zi.receivedYTex = recTex.tex;
					zi.cleanYTex = recTex.tex;
					zi.hasCleanSplit = true;
					zi.activeRect = full;
					zi.hasStepPrior = true;
					zi.estimatedStepDelta = 24.0;
					zi.deadZonePhi = kDeadZonePhiInter;
					zi.zeroCoeffFraction = 0.35;
					zi.isConfirmedPeak = peak;
					zi.hasAnchorComposedMotion = true;
					zi.anchorComposedMotion = still;
					if (withPrev)
						zi.prevPeak = { peakTex.tex, &still, false };
					GpuFrameOutput zo;
					zo.outputYTex = outY.tex;
					zo.outputCleanTex = outClean.tex;
					zo.tdDeltaTex = nullptr; // zero-copy RealTime: P4 smooth scratch comes from the compact arena
					zo.readbackCellDiagnostics = true;
					Assert::IsTrue(zc.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zi, zo, nullptr, nullptr),
						W("C1 ProcessFrameGpu failed: " + zo.lastError).c_str());
					TdV2Plane zoY;
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outY.tex, w, h, zoY));

					if (t == 2)
					{
						// Engagement (fail closed): anchored carry is the last ref -> anchoredCarryRefIdx == activeRefCount - 1.
						Assert::IsTrue(zo.anchoredCarryUsed && cr.anchoredCarryUsed, L"C1: anchored carry must serve on the Kalman frame");
						Assert::AreEqual(static_cast<size_t>(refK), zo.activeRefCount,
							Fmt("C1: Kalman frame must fuse K = %.0f refs (anchor idx = K - 1)", refK).c_str());
						Assert::IsTrue(zo.dpbKalmanUpdatedCells > 0, L"C1: the GPU Kalman bank update must run");
						Assert::IsTrue(cr.dpbKalmanUpdatedCells > 0, L"C1: the CPU Kalman bank update must run");
					}
					if (t == 3)
					{
						Assert::IsTrue(zo.anchoredCarryUsed && cr.anchoredCarryUsed, L"C1: frame 3 must be fed by the bank");
						const double zcVsWrap = MaxAbsDiff(zoY, wr.outputY);
						const double zcVsCpu = Rmse(zoY, cr.outputY);
						const double wrapVsCpu = Rmse(wr.outputY, cr.outputY);
						const double bankEffect = Rmse(cr.outputY, frames[3]);
						Fmt("C1 K=%.0f frame 3: |zc - wrapper| %.6f, RMSE zc-CPU %.6f, RMSE wrapper-CPU %.6f", refK, zcVsWrap, zcVsCpu, wrapVsCpu);
						Assert::IsTrue(bankEffect > 1.0, Fmt("C1 non-vacuity: bank-fed repair only %.4f codes", bankEffect).c_str());
						// Control oracle: the wrapper path (no aliasing: its own outDeltaTex_) matches the CPU oracle.
						Assert::IsTrue(wrapVsCpu <= kGpuCpuParityTol, Fmt("C1 K=%.0f: wrapper vs CPU RMSE %.6f", refK, wrapVsCpu).c_str());
						Assert::IsTrue(zcVsCpu <= kGpuCpuParityTol,
							Fmt("C1 K=%.0f: zero-copy bank-fed output vs CPU oracle RMSE %.6f > %.6f (Kalman read P4 scratch)",
								refK, zcVsCpu, kGpuCpuParityTol).c_str());
						Assert::IsTrue(zcVsWrap <= kZeroCopyWrapperTol,
							Fmt("C1 K=%.0f: zero-copy vs wrapper %.6f > %.6f", refK, zcVsWrap, kZeroCopyWrapperTol).c_str());
					}
				}
			}
			ctx.AssertCleanLog("Ptd_C1_KalmanBankAtK1NotAliasedByPass4SmoothScratchZeroCopyWarp");
		}
	};
}
}
