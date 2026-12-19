// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S5 & TD-S5-OPT Adversarial WARP GPU Tests (2026-11-23_TD-consolidated-plan.md s3.2 TD-S5, s3.4):
// Independent Red-Team verification on real D3D11 WARP (100% deterministic, ZERO silent skips,
// mandatory in-test negative controls per Rule 3 & Rule 8):
//   1. GpuMatchesCpuReferenceWithin1e3CodeAcrossPanObjectLetterboxStrictAndCell
//   2. GpuChromaDeltaApplyMatchesCpuTdS4OnYuvAndRgbPreservingBtbWtw
//   3. ScratchArenaShortageAndAbsentInputsFailVisiblyWithoutSilentFallback
//   4. ZeroNanInfPropagationOnGpuShadersAcrossRefMotionAndGrainInputs
//   5. OffAndShadowModesByteIdenticalAndOffIssuesZeroGpuDispatches
//   6. (Moved pure-CPU M1ReAuditCleanupDeliveredRefNanMalformedSplatAndRgbGuards to TdV2ChromaTests.cpp)
//   7. RealTimeCompactBandPathPreservesBtbWtwGrainFocusAndCutsVram
//   8. ProcessFrameGpuZeroCopyAndCachedChromaReuseMatchCpuWrapper
//   9. GpuSubtleFaceMicroMotionMatchesCpuWithoutWaxSmearing
//  10. PrepackedMotionFixedSlotsPrevNullAndTextureDimensionGuards
//  11. ProcessFrameGpuRejectsInputOutputTextureAliasingVisibly
//  12. GpuPass1FaceMaskForcesExactZeroDeltaOnCpuUploadAndZeroCopy
//  13. GpuCutSeedZeroHygieneZeroCopyRefValidationSingleNanClosureAndNon16PillarboxGeometry
//  14. (M-5 split onto gemini/td-dither-split: SigmaDeltaWarpShaderQ9bAboveBlackNeverDipsBtbWhileTrueBtbPreserved)
//  15. GpuMatchesCpuOnPrevPeak2CodecModelPbInvalidMotionPocsSkipAndSkyBandingParsevalBound
//  16. ZeroCopyTelemetryStandInsAndPersistentOnlyVramUserNoDoubleCount
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/vprenderer/FeatureTextureIdle.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/output/dither/CustomHookParameters.h>
#include <VP-V/modules/output/dither/VpShaderInclude.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Metrics.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Shaders.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include "TdV2ChromaFp32ParityBound.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2GpuWarpNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;
	using namespace TdV2ChromaParity;   // P-TD2: OD-26 derived chroma FP32 parity bound (TdV2ChromaFp32ParityBound.h)

	constexpr double kPi = 3.14159265358979323846;
	constexpr double kGpuCpuParityTol = 1e-3; // 1e-3 of a 10-bit code (plan s3.2 TD-S5)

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

	// ---- Deterministic RAII D3D11 WARP Context (ZERO silent skips!) ----
	struct WarpGpuContext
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
				auto* self = static_cast<WarpGpuContext*>(priv);
				if (self->capturedLog.size() < 65536u)
				{
					self->capturedLog += msg;
					self->capturedLog += "\n";
				}
			}
		}

		WarpGpuContext()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &WarpGpuContext::OnPlLog;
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

		~WarpGpuContext()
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
			Assert::IsNotNull(log, L"pl_log_create failed on WARP fixture");
			Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP fixture");
			Assert::IsNotNull(gpu, L"WARP pl_d3d11->gpu is null");
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP GPU");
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

		WarpGpuContext(const WarpGpuContext&) = delete;
		WarpGpuContext& operator=(const WarpGpuContext&) = delete;
	};

	// RAII guard so TdV2GpuEngine textures are always destroyed before WarpGpuContext tears down pl_d3d11.
	struct GpuEngineGuard
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine engine;

		explicit GpuEngineGuard(pl_gpu g, const Config& cfg = Config{})
			: gpu(g), engine(cfg)
		{
		}

		~GpuEngineGuard()
		{
			engine.Release(gpu);
		}

		GpuEngineGuard(const GpuEngineGuard&) = delete;
		GpuEngineGuard& operator=(const GpuEngineGuard&) = delete;
	};

	static std::wstring FormatMsg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[384];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static std::wstring FormatTagMsg(const char* tag, const char* fmt, double a = 0.0, double b = 0.0)
	{
		char detail[256];
		std::snprintf(detail, sizeof(detail), fmt, a, b);
		std::string s = std::string(tag ? tag : "") + ": " + detail;
		return std::wstring(s.begin(), s.end());
	}

	static std::string RepoRootFromFile()
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		const size_t pos = path.rfind("\\src\\");
		Assert::IsTrue(pos != std::string::npos, L"Could not locate \\src\\ in __FILE__ path");
		path.resize(pos + 1);
		return path;
	}

	// Exact IEEE-754 binary16 (FP16) quantization & overflow model for Rule-3 precision negative controls:
	// 10-bit significand (ulp = 2^(e-10) for normal values), max finite = 65504.0, overflows to +/-Inf beyond.
	static double SimulateFp16Quantize(double v)
	{
		if (!std::isfinite(v))
			return v;
		const double av = std::fabs(v);
		if (av > 65504.0)
			return (v >= 0.0) ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity();
		if (av == 0.0)
			return 0.0;
		const int exp = (std::max)(-14, static_cast<int>(std::floor(std::log2(av))));
		const double step = std::ldexp(1.0, exp - 10);
		return std::nearbyint(v / step) * step;
	}

	// Production `TdV2::HalfResLowBandSplit` (TdV2ReferenceEngine.h) is invoked directly for SC-05 physics checks.

	// ---- Synthetic Physics Scene Generators (10-bit code domain) ----
	static double SyntheticSceneSample(double x, double y)
	{
		const double base = 460.0 + 85.0 * std::sin(2.0 * kPi * x / 67.0 + 0.3) * std::cos(2.0 * kPi * y / 59.0 - 0.2);
		const double mid  = 24.0 * std::sin(2.0 * kPi * (x / 11.0 + y / 15.0) + 0.7)
		                  + 18.0 * std::cos(2.0 * kPi * (x / 13.0 - y / 17.0) + 1.1);
		const double fine = 15.0 * std::sin(2.0 * kPi * (x / 4.3 + y / 6.7) + 0.4)
		                  + 12.0 * std::cos(2.0 * kPi * (x / 5.7 - y / 4.9) + 1.9);
		return base + mid + fine;
	}

	static TdV2Plane RenderScene(int w, int h, double shiftX, double shiftY)
	{
		TdV2Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				p.at(x, y) = SyntheticSceneSample(static_cast<double>(x) - shiftX, static_cast<double>(y) - shiftY);
		return p;
	}

	static TdV2Plane AddCodingDamage(const TdV2Plane& master, double sigma, uint32_t seed, double fineAtten, const ActiveRect& ar)
	{
		TdV2Plane out = master;
		if (fineAtten > 0.0)
		{
			const ThreeBandPlanes b = DecomposeActiveBands(master, ar);
			for (int y = ar.y0; y < ar.y1; ++y)
				for (int x = ar.x0; x < ar.x1; ++x)
					out.at(x, y) = master.at(x, y) - fineAtten * b.H.at(x, y);
		}
		std::mt19937 rng(seed);
		std::normal_distribution<double> nd(0.0, sigma);
		for (int y = ar.y0; y < ar.y1; ++y)
			for (int x = ar.x0; x < ar.x1; ++x)
				out.at(x, y) += nd(rng);
		return out;
	}

	static void FillLetterboxBars(TdV2Plane& p, const ActiveRect& ar, double topVal, double botVal)
	{
		for (int y = 0; y < p.h; ++y)
		{
			if (y < ar.y0)
			{
				for (int x = 0; x < p.w; ++x)
					p.at(x, y) = topVal;
			}
			else if (y >= ar.y1)
			{
				for (int x = 0; x < p.w; ++x)
					p.at(x, y) = botVal;
			}
		}
	}

	static TdV2Plane SubtractPlanes(const TdV2Plane& a, const TdV2Plane& b)
	{
		Assert::AreEqual(a.w, b.w, L"SubtractPlanes width mismatch");
		Assert::AreEqual(a.h, b.h, L"SubtractPlanes height mismatch");
		TdV2Plane out(a.w, a.h, 0.0);
		for (size_t i = 0; i < out.v.size(); ++i)
			out.v[i] = a.v[i] - b.v[i];
		return out;
	}

	static double MaxAbsDiffRect(const TdV2Plane& a, const TdV2Plane& b, const ActiveRect& r)
	{
		if (a.w != b.w || a.h != b.h)
			return std::numeric_limits<double>::infinity();
		double m = 0.0;
		for (int y = r.y0; y < r.y1; ++y)
		{
			for (int x = r.x0; x < r.x1; ++x)
			{
				const double av = a.at(x, y);
				const double bv = b.at(x, y);
				if (!std::isfinite(av) || !std::isfinite(bv))
					return std::numeric_limits<double>::infinity();
				const double d = std::fabs(av - bv);
				if (d > m) m = d;
			}
		}
		return m;
	}

	static double MaxAbsDiffFull(const TdV2Plane& a, const TdV2Plane& b)
	{
		return MaxAbsDiffRect(a, b, ActiveRect::Full(a.w, a.h));
	}

	static double PlaneMse(const TdV2Plane& a, const TdV2Plane& b, const ActiveRect& r)
	{
		if (a.w != b.w || a.h != b.h)
			return std::numeric_limits<double>::infinity();
		double sumSq = 0.0;
		size_t n = 0;
		for (int y = r.y0; y < r.y1; ++y)
		{
			for (int x = r.x0; x < r.x1; ++x)
			{
				const double d = a.at(x, y) - b.at(x, y);
				sumSq += d * d;
				++n;
			}
		}
		return n > 0 ? (sumSq / static_cast<double>(n)) : 0.0;
	}

	using CellWeightArr = std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>;

	// P-TD2 D2-lean: per luma cell, mean square of (cur - master) over the coded pixels whose sited luma position falls in
	// that cell (the fixture's KNOWN current-frame error variance sigma_cur^2).
	static std::vector<double> CellMeanSquareError(const TdV2Plane& cur, const TdV2Plane& master, const SitingSpec& siting,
	                                               int subX, int subY, int cellPx, int cw, int ch)
	{
		const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		std::vector<double> sum(nCells, 0.0);
		std::vector<double> cnt(nCells, 0.0);
		for (int cy = 0; cy < cur.h; ++cy)
		{
			const double ly = siting.CodedToLumaY(static_cast<double>(cy), subY);
			const int mcy = (std::max)(0, (std::min)(ch - 1, static_cast<int>(std::floor(ly)) / cellPx));
			for (int cx = 0; cx < cur.w; ++cx)
			{
				const double lx = siting.CodedToLumaX(static_cast<double>(cx), subX);
				const int mcx = (std::max)(0, (std::min)(cw - 1, static_cast<int>(std::floor(lx)) / cellPx));
				const size_t ci = static_cast<size_t>(mcy) * static_cast<size_t>(cw) + static_cast<size_t>(mcx);
				const double d = cur.at(cx, cy) - master.at(cx, cy);
				sum[ci] += d * d;
				cnt[ci] += 1.0;
			}
		}
		for (size_t i = 0; i < nCells; ++i)
			sum[i] = cnt[i] > 0.0 ? sum[i] / cnt[i] : 0.0;
		return sum;
	}

	// P-TD2 D2-lean (ptd-spec C3 item 2): predicted MSE excess of weight set A over weight set B from the known error
	// model, per band b and cell: MSE(w) = (1 - sum_k w_k)^2 sigma_cur^2 + sum_k w_k^2 sigma_ref^2 (independent zero-mean
	// errors). Returns max over bands of mean_cells(MSE(wA) - MSE(wB)); non-finite or negative weights count as 0, as the
	// engines do. Identical weight arrays give exactly 0.
	static double PredictedWeightModelExcess(const CellWeightArr& wA, const CellWeightArr& wB, int activeK, int cw, int ch,
	                                         const std::vector<double>& curErrVar, double refErrVar)
	{
		const size_t nCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
		auto wAt = [&](const CellWeightArr& w, int b, int k, size_t ci) -> double
		{
			const std::vector<double>& v = w[static_cast<size_t>(b)][static_cast<size_t>(k)];
			if (ci >= v.size())
				return 0.0;
			return (std::isfinite(v[ci]) && v[ci] > 0.0) ? v[ci] : 0.0;
		};
		auto cellMse = [&](const CellWeightArr& w, int b, size_t ci) -> double
		{
			double sumW = 0.0;
			double refPart = 0.0;
			for (int k = 0; k < activeK; ++k)
			{
				const double wk = wAt(w, b, k, ci);
				sumW += wk;
				refPart += wk * wk * refErrVar;
			}
			return (1.0 - sumW) * (1.0 - sumW) * curErrVar[ci] + refPart;
		};
		double worst = -std::numeric_limits<double>::infinity();
		for (int b = 0; b < 3; ++b)
		{
			double acc = 0.0;
			for (size_t ci = 0; ci < nCells; ++ci)
				acc += cellMse(wA, b, ci) - cellMse(wB, b, ci);
			worst = (std::max)(worst, acc / static_cast<double>(nCells));
		}
		return worst;
	}

	static double MaxAbsPlane(const TdV2Plane& a, const ActiveRect& r)
	{
		double m = 0.0;
		for (int y = r.y0; y < r.y1; ++y)
		{
			for (int x = r.x0; x < r.x1; ++x)
			{
				const double v = a.at(x, y);
				if (!std::isfinite(v))
					return std::numeric_limits<double>::infinity();
				const double d = std::fabs(v);
				if (d > m) m = d;
			}
		}
		return m;
	}

	static void AssertAllFinitePlane(const TdV2Plane& p, const wchar_t* label)
	{
		Assert::IsFalse(p.Empty(), label);
		for (size_t i = 0; i < p.v.size(); ++i)
		{
			if (!std::isfinite(p.v[i]))
			{
				Assert::Fail(label);
			}
		}
	}

	static void AssertAllFiniteTdMaps(const std::vector<TdMapsView::Block>& maps, const wchar_t* label)
	{
		Assert::IsFalse(maps.empty(), label);
		for (const auto& blk : maps)
		{
			for (int f = 0; f < TdMapsView::kFields; ++f)
			{
				if (!std::isfinite(blk.f[f]))
					Assert::Fail(label);
			}
		}
	}

	// Compare all 12 TdMapsView fields in consistent linear code / dimensionless units:
	// kResidual stores variance (code^2), so convert to RMS codes sqrt(max(0, v)) for 1e-3 code parity
	// while also checking exact integer parity on discrete flags kValidity and kBandMask.
	static double MaxTdMapsDiff(const std::vector<TdMapsView::Block>& a, const std::vector<TdMapsView::Block>& b,
	                            int* worstField = nullptr, double* worstA = nullptr, double* worstB = nullptr)
	{
		if (a.size() != b.size())
			return std::numeric_limits<double>::infinity();
		double m = 0.0;
		for (size_t i = 0; i < a.size(); ++i)
		{
			for (int f = 0; f < TdMapsView::kFields; ++f)
			{
				double av = static_cast<double>(a[i].f[f]);
				double bv = static_cast<double>(b[i].f[f]);
				if (!std::isfinite(av) || !std::isfinite(bv))
					return std::numeric_limits<double>::infinity();
				if (f == TdMapsView::kResidual)
				{
					av = std::sqrt((std::max)(0.0, av));
					bv = std::sqrt((std::max)(0.0, bv));
				}
				const double d = std::fabs(av - bv);
				if (d > m)
				{
					m = d;
					if (worstField) *worstField = f;
					if (worstA) *worstA = av;
					if (worstB) *worstB = bv;
				}
			}
		}
		return m;
	}

	// Naive unprotected bilinear full-frame warp (ignores ActiveRect bars and motion/overlay gates) for negative controls.
	static TdV2Plane NaiveUngatedWarpWholeFrame(const TdV2Plane& ref, double mvx, double mvy)
	{
		TdV2Plane out(ref.w, ref.h, 0.0);
		for (int y = 0; y < ref.h; ++y)
		{
			for (int x = 0; x < ref.w; ++x)
			{
				const double sx = (std::max)(0.0, (std::min)(static_cast<double>(ref.w - 1), static_cast<double>(x) + mvx));
				const double sy = (std::max)(0.0, (std::min)(static_cast<double>(ref.h - 1), static_cast<double>(y) + mvy));
				const int ix0 = static_cast<int>(std::floor(sx));
				const int iy0 = static_cast<int>(std::floor(sy));
				const int ix1 = (std::min)(ref.w - 1, ix0 + 1);
				const int iy1 = (std::min)(ref.h - 1, iy0 + 1);
				const double fx = sx - ix0;
				const double fy = sy - iy0;
				const double v00 = ref.at(ix0, iy0);
				const double v10 = ref.at(ix1, iy0);
				const double v01 = ref.at(ix0, iy1);
				const double v11 = ref.at(ix1, iy1);
				out.at(x, y) = (v00 + (v10 - v00) * fx) * (1.0 - fy) + (v01 + (v11 - v01) * fx) * fy;
			}
		}
		return out;
	}

	// Plant a sharp focused target in cell (0, 2) on peak refs and its optically defocused (sigma=4.5)
	// counterpart in current clean so physics-derived Parseval rack-focus veto fires naturally on BOTH CPU and GPU.
	static void StampRackFocusCell(TdV2Plane& curClean, TdV2Plane& prevRef, TdV2Plane& nextRef,
	                               double prevMvx, double prevMvy, double nextMvx, double nextMvy)
	{
		// Cell (0, 2) is x in [0, 16), y in [32, 48).
		// Sharp periodic focused stripes (period 8 px in M-band passband) + broad step envelope in D3 band,
		// optically defocused with sigma = 4.5 in curClean -> refF ~ 0.65, curF ~ 0.04, refF - curF >> fShiftDelta (0.191).
		auto sharpTarget = [](double gx, double gy) -> double
		{
			const double env = (gx < 8.0) ? 340.0 : 580.0;
			const double bars = 120.0 * std::sin(2.0 * kPi * gx / 8.0) + 40.0 * std::cos(2.0 * kPi * gy / 8.0);
			return env + bars;
		};

		auto stampSharp = [&](TdV2Plane& p, double ox, double oy)
		{
			for (int y = 26; y < 54; ++y)
			{
				const int gy = y + static_cast<int>(std::lround(oy));
				if (gy < 4 || gy >= 60) continue;
				for (int x = 0; x < 22; ++x)
				{
					const double gx = static_cast<double>(x) - ox;
					p.at(x, gy) = sharpTarget(gx, static_cast<double>(y));
				}
			}
		};
		stampSharp(prevRef, prevMvx, prevMvy);
		stampSharp(nextRef, nextMvx, nextMvy);

		// Optical defocus of sharpTarget by Gaussian PSF sigma = 4.5:
		//   - sinusoid of period P is attenuated by exp(-2 * pi^2 * sigma^2 / P^2) ~= exp(-6.24) ~= 0.0019
		//   - step edge env blurs to erf((x - 8) / (sqrt(2) * sigma))
		const double blurSigma = 4.5;
		const double invDenom = 1.0 / (std::sqrt(2.0) * blurSigma);
		const double atten = std::exp(-2.0 * kPi * kPi * blurSigma * blurSigma / 64.0);
		for (int y = 32; y < 48; ++y)
		{
			for (int x = 0; x < 16; ++x)
			{
				const double gx = static_cast<double>(x);
				const double gy = static_cast<double>(y);
				const double envBlur = 340.0 + 240.0 * 0.5 * (1.0 + std::erf((gx - 8.0) * invDenom));
				const double barsBlur = atten * (120.0 * std::sin(2.0 * kPi * gx / 8.0) + 40.0 * std::cos(2.0 * kPi * gy / 8.0));
				curClean.at(x, y) = envBlur + barsBlur;
			}
		}
	}

	// Build a comprehensive multi-feature 64x64 frame covering pan, fast object, Overlay, DynamicTexture,
	// non-8-aligned letterbox bars (y0=4, y1=60), natural rack-focus cell, and Layer-4 TdGuardPort grain pressure.
	struct ComplexSceneBundle
	{
		int w = 64;
		int h = 64;
		int cellsW = 4;
		int cellsH = 4;
		ActiveRect active{ 0, 4, 64, 60 };
		TdV2Plane curClean;
		TdV2Plane ownGrain;
		TdV2Plane receivedY;
		TdV2Plane prevClean;
		TdV2Plane nextClean;
		CellMotionField prevMf;
		CellMotionField nextMf;
		CellMotionField carryMf;
		std::vector<double> retainedGrainVar;
	};

	static ComplexSceneBundle BuildComplexFrame(int frameIdx, double camDx, double camDy, bool stampSpecialRegions)
	{
		ComplexSceneBundle b;
		const double t = static_cast<double>(frameIdx);
		const TdV2Plane masterCur  = RenderScene(b.w, b.h, t * camDx, t * camDy);
		const TdV2Plane masterPrev = RenderScene(b.w, b.h, (t - 1.0) * camDx, (t - 1.0) * camDy);
		const TdV2Plane masterNext = RenderScene(b.w, b.h, (t + 1.0) * camDx, (t + 1.0) * camDy);

		// Coding noise on current valley frame, cleaner peak refs.
		b.curClean  = AddCodingDamage(masterCur, 8.0, 1001u + static_cast<uint32_t>(frameIdx * 37), 0.30, b.active);
		b.prevClean = AddCodingDamage(masterPrev, 1.5, 2003u + static_cast<uint32_t>(frameIdx * 37), 0.0, b.active);
		b.nextClean = AddCodingDamage(masterNext, 1.5, 3007u + static_cast<uint32_t>(frameIdx * 37), 0.0, b.active);

		// Motion fields: cur -> prev is (-camDx, -camDy); cur -> next is (+camDx, +camDy).
		b.prevMf  = CellMotionField::Uniform(b.cellsW, b.cellsH, -camDx, -camDy, -camDx, -camDy, RegionMotionClass::Camera);
		b.nextMf  = CellMotionField::Uniform(b.cellsW, b.cellsH, +camDx, +camDy, +camDx, +camDy, RegionMotionClass::Camera);
		b.carryMf = CellMotionField::Uniform(b.cellsW, b.cellsH, -camDx, -camDy, -camDx, -camDy, RegionMotionClass::Camera);

		b.ownGrain = TdV2Plane(b.w, b.h, 0.0);
		b.retainedGrainVar.assign(static_cast<size_t>(b.cellsW * b.cellsH), 0.0);

		if (stampSpecialRegions)
		{
			// 1. Cell (0, 1): Overlay (x in [0,16), y in [16,32)) — bright static subtitle/UI block.
			const size_t ovIdx = 1u * b.cellsW + 0u;
			b.prevMf.cls[ovIdx] = RegionMotionClass::Overlay;
			b.nextMf.cls[ovIdx] = RegionMotionClass::Overlay;
			b.carryMf.cls[ovIdx] = RegionMotionClass::Overlay;
			for (int y = 16; y < 32; ++y)
				for (int x = 0; x < 16; ++x)
					b.curClean.at(x, y) = ((x + y) % 4 < 2) ? 890.0 : 840.0;

			// 2. Cell (3, 1): DynamicTexture (x in [48,64), y in [16,32)) — chaotic shimmering water.
			const size_t dtIdx = 1u * b.cellsW + 3u;
			b.prevMf.cls[dtIdx] = RegionMotionClass::DynamicTexture;
			b.nextMf.cls[dtIdx] = RegionMotionClass::DynamicTexture;
			b.carryMf.cls[dtIdx] = RegionMotionClass::DynamicTexture;
			std::mt19937 dtRng(4011u + static_cast<uint32_t>(frameIdx * 13));
			std::uniform_real_distribution<double> dtDist(-45.0, 45.0);
			for (int y = 16; y < 32; ++y)
				for (int x = 48; x < 64; ++x)
					b.curClean.at(x, y) = 420.0 + dtDist(dtRng);

			// 3. Cell (2, 2): Fast moving Object (x in [32,48), y in [32,48)) — sharp bright moving box.
			const size_t objIdx = 2u * b.cellsW + 2u;
			b.prevMf.cls[objIdx] = RegionMotionClass::Object;
			b.nextMf.cls[objIdx] = RegionMotionClass::Object;
			b.carryMf.cls[objIdx] = RegionMotionClass::Object;
			b.prevMf.vx[objIdx]  = -camDx + 5.0;  b.prevMf.vy[objIdx]  = -camDy - 3.0;
			b.nextMf.vx[objIdx]  = +camDx - 5.0;  b.nextMf.vy[objIdx]  = +camDy + 3.0;
			b.carryMf.vx[objIdx] = -camDx + 5.0;  b.carryMf.vy[objIdx] = -camDy - 3.0;
			for (int y = 35; y < 45; ++y)
				for (int x = 35; x < 45; ++x)
					b.curClean.at(x, y) = 810.0;

			// 4. Cell (0, 2): Rack-focus cell (sharp edge in prev/next, optically defocused sigma=4.5 in cur).
			StampRackFocusCell(b.curClean, b.prevClean, b.nextClean, -camDx, -camDy, +camDx, +camDy);

			// 5. Layer-4 TdGuardPort grain pressure on smooth-background Camera cells (1, 0) and (2, 0):
			// Smooth sky/wall clean master (near-zero texture fine energy) + coding noise (sigma=5.0) +
			// leaked grain (sigma=5.5, retainedGrainVar=30.0) + ownGrain (sigma=1.5).
			// Temporal blending recovers the smooth background in candClean, dropping fine variance below
			// 0.98^2 * (ownGrainFineE + retainedGrainVar * gains.fine) -> TdGuardPort MUST intervene on
			// outputY ONLY while leaving outputClean / carryClean strictly grain-free!
			std::mt19937 gRng(7777u + static_cast<uint32_t>(frameIdx * 19));
			std::normal_distribution<double> gOwnDist(0.0, 1.5);
			std::normal_distribution<double> gLeakDist(0.0, 5.5);
			std::normal_distribution<double> gCodeDist(0.0, 5.0);
			for (int y = b.active.y0; y < 16; ++y)
			{
				for (int x = 16; x < 48; ++x)
				{
					const double smoothSky = 420.0 + 0.4 * static_cast<double>(x) + 0.3 * static_cast<double>(y);
					b.prevClean.at(x, y) = smoothSky;
					b.nextClean.at(x, y) = smoothSky;
					b.curClean.at(x, y) = smoothSky + gLeakDist(gRng) + gCodeDist(gRng);
					b.ownGrain.at(x, y) = gOwnDist(gRng);
				}
			}
			b.retainedGrainVar[0u * b.cellsW + 1u] = 30.0;
			b.retainedGrainVar[0u * b.cellsW + 2u] = 30.0;
		}

		// Distinct letterbox bars on current frame vs peak refs so any bar bleed is immediately exposed.
		FillLetterboxBars(b.curClean,  b.active, 64.0,  72.0);
		FillLetterboxBars(b.prevClean, b.active, 130.0, 145.0);
		FillLetterboxBars(b.nextClean, b.active, 135.0, 150.0);

		b.receivedY = TdV2Plane(b.w, b.h, 0.0);
		for (size_t i = 0; i < b.receivedY.v.size(); ++i)
			b.receivedY.v[i] = b.curClean.v[i] + b.ownGrain.v[i];

		return b;
	}

	static FrameProcessInput MakeFrameInput(ComplexSceneBundle& b, uint64_t seq, bool withPeaks,
	                                        bool transformIdentified8x8, bool isCut = false)
	{
		FrameProcessInput in;
		in.seq = seq;
		in.receivedY = b.receivedY;
		in.hasCleanSplit = true;
		in.cleanY = b.curClean;
		in.retainedGrainVar = b.retainedGrainVar;
		in.activeRect = b.active;
		in.hasStepPrior = true;
		in.estimatedStepDelta = 24.0;
		in.deadZonePhi = kDeadZonePhiInter;
		in.zeroCoeffFraction = 0.35;
		in.transformIdentified8x8 = transformIdentified8x8;
		in.isCutOrSpanInvalid = isCut;
		in.carryMotion = b.carryMf;
		in.hasCarryMotion = true;
		if (withPeaks)
		{
			in.prevPeak.cleanPlane = &b.prevClean;
			in.prevPeak.motion = &b.prevMf;
			in.nextPeak.cleanPlane = &b.nextClean;
			in.nextPeak.motion = &b.nextMf;
		}
		return in;
	}

	static void AssertCpuGpuFrameParity(const FrameProcessResult& cpu, const GpuProcessResult& gpu,
	                                    const TdV2Plane& curClean, const TdV2Plane& receivedY,
	                                    const ActiveRect& active, const char* tag)
	{
		Assert::IsTrue(gpu.succeeded, FormatTagMsg(tag, "GPU ProcessFrame failed").c_str());
		AssertAllFinitePlane(gpu.outputY, L"GPU outputY contains NaN/Inf");
		AssertAllFinitePlane(gpu.outputClean, L"GPU outputClean contains NaN/Inf");
		AssertAllFinitePlane(gpu.tdDelta, L"GPU tdDelta contains NaN/Inf");
		AssertAllFiniteTdMaps(gpu.tdMaps, L"GPU tdMaps contains NaN/Inf");

		const TdV2Plane cpuDelta = SubtractPlanes(cpu.outputClean, curClean);

		const double diffY = MaxAbsDiffFull(gpu.outputY, cpu.outputY);
		const double diffClean = MaxAbsDiffFull(gpu.outputClean, cpu.outputClean);
		const double diffDelta = MaxAbsDiffFull(gpu.tdDelta, cpuDelta);

		Assert::IsTrue(diffY <= kGpuCpuParityTol,
			FormatTagMsg(tag, "outputY |GPU-CPU|=%.6f > %.6f", diffY, kGpuCpuParityTol).c_str());
		Assert::IsTrue(diffClean <= kGpuCpuParityTol,
			FormatTagMsg(tag, "outputClean |GPU-CPU|=%.6f > %.6f", diffClean, kGpuCpuParityTol).c_str());
		Assert::IsTrue(diffDelta <= kGpuCpuParityTol,
			FormatTagMsg(tag, "tdDelta |GPU-CPU|=%.6f > %.6f", diffDelta, kGpuCpuParityTol).c_str());
		Assert::AreEqual(cpu.tdMaps.size(), gpu.tdMaps.size(), L"tdMaps cell count mismatch");
		// C21: GPU td.maps is stored in RGBA16F (IEEE-754 binary16, 10-bit significand) while CPU is float32.
		// Derive exact per-field binary16 quantization bound: max(1e-3, 1.5 * ULP_fp16(|cpuVal|)).
		auto fp16Ulp = [](double v) -> double
		{
			const double a = std::fabs(v);
			if (a < 6.103515625e-5)
				return 5.960464477539063e-8;
			int exp = 0;
			std::frexp(a, &exp);
			return std::ldexp(1.0, (exp - 1) - 10);
		};
		for (size_t i = 0; i < gpu.tdMaps.size(); ++i)
		{
			for (int f = 0; f < TdMapsView::kFields; ++f)
			{
				const double gv = static_cast<double>(gpu.tdMaps[i].f[f]);
				const double cv = static_cast<double>(cpu.tdMaps[i].f[f]);
				const double diff = std::fabs(gv - cv);
				const double mapTol = (std::max)(kGpuCpuParityTol, 1.5 * fp16Ulp(cv));
				if (diff > mapTol)
				{
					char msg[256];
					std::snprintf(msg, sizeof(msg), "%s: tdMaps field=%s (%d) |GPU(%.6f)-CPU(%.6f)|=%.6f > %.6f",
						tag, TdMapsView::Name(f), f, gv, cv, diff, mapTol);
					std::string s(msg);
					Assert::Fail(std::wstring(s.begin(), s.end()).c_str());
				}
			}
		}
		// Exact discrete bitmask / validity parity on every cell of tdMaps.
		for (size_t i = 0; i < gpu.tdMaps.size(); ++i)
		{
			Assert::AreEqual(cpu.tdMaps[i].f[TdMapsView::kValidity], gpu.tdMaps[i].f[TdMapsView::kValidity],
				L"tdMaps kValidity exact mismatch");
			Assert::AreEqual(cpu.tdMaps[i].f[TdMapsView::kBandMask], gpu.tdMaps[i].f[TdMapsView::kBandMask],
				L"tdMaps kBandMask exact mismatch");
		}

		// Bit-identical letterbox bars (y < active.y0 and y >= active.y1).
		const ActiveRect topBar{ 0, 0, receivedY.w, active.y0 };
		const ActiveRect botBar{ 0, active.y1, receivedY.w, receivedY.h };
		Assert::AreEqual(0.0, MaxAbsDiffRect(gpu.outputY, receivedY, topBar), L"Top letterbox bar corrupted on GPU");
		Assert::AreEqual(0.0, MaxAbsDiffRect(gpu.outputY, receivedY, botBar), L"Bottom letterbox bar corrupted on GPU");
		Assert::AreEqual(0.0, MaxAbsPlane(gpu.tdDelta, topBar), L"Top letterbox tdDelta non-zero on GPU");
		Assert::AreEqual(0.0, MaxAbsPlane(gpu.tdDelta, botBar), L"Bottom letterbox tdDelta non-zero on GPU");

		// Exact diagnostic count parity between CPU and GPU.
		Assert::AreEqual(cpu.cellsW, gpu.cellsW, L"cellsW parity mismatch");
		Assert::AreEqual(cpu.cellsH, gpu.cellsH, L"cellsH parity mismatch");
		Assert::AreEqual(cpu.activeRefCount, gpu.activeRefCount, L"activeRefCount parity mismatch");
		Assert::AreEqual(cpu.focusVetoCells, gpu.focusVetoCells, L"focusVetoCells parity mismatch");
		Assert::AreEqual(cpu.guardViolationCells, gpu.guardViolationCells, L"guardViolationCells parity mismatch");
		Assert::AreEqual(cpu.nonFiniteCells, gpu.nonFiniteCells, L"nonFiniteCells parity mismatch");
		Assert::AreEqual(cpu.singularCells, gpu.singularCells, L"singularCells parity mismatch");
		Assert::AreEqual(cpu.singleRefA2Cells, gpu.singleRefA2Cells, L"singleRefA2Cells parity mismatch");
		Assert::AreEqual(cpu.motionStandInRefs, gpu.motionStandInRefs, L"motionStandInRefs parity mismatch");
		Assert::AreEqual(cpu.borderBilinearPixels, gpu.borderBilinearPixels, L"borderBilinearPixels parity mismatch");
		Assert::AreEqual(cpu.carryUsed, gpu.carryUsed, L"carryUsed parity mismatch");
		Assert::AreEqual(cpu.carryReset, gpu.carryReset, L"carryReset parity mismatch");
	}

	TEST_CLASS(TdV2GpuWarpTests)
	{
	public:
		// =========================================================================
		// 1. Multi-frame D3D11 WARP GPU vs CPU Identity across Pan, Fast Object,
		//    Overlay, DynamicTexture, Non-8-Aligned Letterbox, Carry, Cut,
		//    Rack-Focus, Layer-4 TdGuardPort, Transform-Unknown & 8x8 STRICT/CELL
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuMatchesCpuReferenceWithin1e3CodeAcrossPanObjectLetterboxStrictAndCell)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuMatchesCpuReferenceWithin1e3CodeAcrossPanObjectLetterboxStrictAndCell)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = true;
			cfg.residualMode = ResidualMode::Cell;
			cfg.cellProjIterations = 2;

			TdV2ReferenceEngine cpuEng(cfg);
			GpuEngineGuard gpuGuard(ctx.gpu, cfg);
			StandInRegistry cpuSi, gpuSi;

			const double camDx = 1.5;
			const double camDy = 0.5;

			// ---- Frame 0: Seed recurrent carryClean (no peaks yet) ----
			{
				ComplexSceneBundle f0 = BuildComplexFrame(0, camDx, camDy, /*stampSpecialRegions=*/true);
				FrameProcessInput in0 = MakeFrameInput(f0, 0, /*withPeaks=*/false, /*transformIdentified8x8=*/false);
				const FrameProcessResult cpu0 = cpuEng.ProcessFrame(in0, &cpuSi);
				const GpuProcessResult gpu0 = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in0, nullptr, &gpuSi);

				Assert::IsTrue(gpu0.succeeded, L"Frame 0 seed failed on GPU");
				Assert::IsTrue(cpuEng.HasCarry() && gpuGuard.engine.HasCarry(), L"Frame 0 must seed carry on CPU & GPU");
				Assert::AreEqual(static_cast<size_t>(0), gpu0.activeRefCount, L"Frame 0 activeRefCount must be 0");
				Assert::AreEqual(0.0, MaxAbsDiffFull(gpu0.outputY, cpu0.outputY), L"Frame 0 outputY mismatch");
				Assert::AreEqual(0.0, MaxAbsDiffFull(gpu0.outputClean, cpu0.outputClean), L"Frame 0 outputClean mismatch");
			}

			// ---- Frame 1: Transform-unknown ResidualMode::Cell + Carry (K=3) + All Hazards ----
			{
				ComplexSceneBundle f1 = BuildComplexFrame(1, camDx, camDy, /*stampSpecialRegions=*/true);
				FrameProcessInput in1 = MakeFrameInput(f1, 1, /*withPeaks=*/true, /*transformIdentified8x8=*/false);

				cpuSi.Reset();
				gpuSi.Reset();
				const FrameProcessResult cpu1 = cpuEng.ProcessFrame(in1, &cpuSi);
				const GpuProcessResult gpu1 = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, nullptr, &gpuSi);

				AssertCpuGpuFrameParity(cpu1, gpu1, f1.curClean, f1.receivedY, f1.active, "Frame1-CellUnknown");

				// Exact StandInRegistry parity between CPU and GPU on Frame 1 (M3 / L4),
				// except LOW-2 GpuPrivateScratchFallback which MUST engage on GPU when arena == nullptr.
				for (size_t sk = 0; sk < static_cast<size_t>(StandInKind::Count); ++sk)
				{
					const auto kind = static_cast<StandInKind>(sk);
					if (kind == StandInKind::GpuPrivateScratchFallback)
					{
						Assert::IsFalse(cpuSi.IsActive(kind), L"CPU engine must never engage GpuPrivateScratchFallback");
						Assert::IsTrue(gpuSi.IsActive(kind), L"GPU engine with arena==nullptr must engage GpuPrivateScratchFallback");
					}
					else
					{
						Assert::AreEqual(cpuSi.IsActive(kind), gpuSi.IsActive(kind),
							FormatTagMsg(MetaOf(kind).catalogKey, "Frame 1 StandInRegistry CPU vs GPU mismatch").c_str());
					}
				}
				Assert::IsTrue(gpuSi.IsActive(StandInKind::BandMemoW2), L"Frame 1 must engage BandMemoW2");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::FocusMapK32), L"Frame 1 must engage FocusMapK32");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::GrainGuardW4c), L"Frame 1 must engage GrainGuardW4c");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::TransformUnknownBound), L"Frame 1 must engage TransformUnknownBound");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::BorderBilinearFallback), L"Frame 1 must engage BorderBilinearFallback");

				// Non-vacuity checks: every feature genuinely exercised!
				Assert::IsTrue(gpu1.carryUsed, L"Frame 1 must use recurrent carry-forward");
				Assert::AreEqual(static_cast<size_t>(3), gpu1.activeRefCount, L"Frame 1 must fuse 3 refs (prev+next+carry)");
				Assert::IsTrue(gpu1.focusVetoCells >= 1u, L"Frame 1 natural rack-focus veto must trigger (>= 1 cell)");
				Assert::IsTrue(gpu1.guardViolationCells >= 1u, L"Frame 1 Layer-4 TdGuardPort must intervene (>= 1 cell)");
				Assert::IsTrue(gpu1.borderBilinearPixels > 0u, L"Frame 1 pan must exercise active-rect border bilinear");
				Assert::IsTrue(gpu1.dispatchCount > 0, L"Frame 1 must execute GPU dispatches");

				// Exact Overlay zero delta in cell (0, 1): x in [0, 16), y in [16, 32).
				const ActiveRect overlayRect{ 0, 16, 16, 32 };
				Assert::AreEqual(0.0, MaxAbsPlane(gpu1.tdDelta, overlayRect), L"Overlay cell must have exact 0.0 tdDelta on GPU");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gpu1.outputY, f1.receivedY, overlayRect), L"Overlay cell must be untouched on GPU");

				// Fast moving object cell (2, 2): x in [32, 48), y in [32, 48) protected.
				const ActiveRect objRect{ 32, 32, 48, 48 };
				Assert::AreEqual(0.0, MaxAbsPlane(gpu1.tdDelta, objRect), L"Fast object cell must have exact 0.0 tdDelta on GPU");

				// Layer-4 purity invariant: outputClean / carryClean stays strictly grain-free (curClean + tdDelta),
				// while outputY receives genuine Layer-4 add-back on violated cells!
				TdV2Plane expectedClean(f1.w, f1.h, 0.0);
				TdV2Plane cleanPlusOwnGrain(f1.w, f1.h, 0.0);
				for (size_t i = 0; i < expectedClean.v.size(); ++i)
				{
					expectedClean.v[i] = f1.curClean.v[i] + gpu1.tdDelta.v[i];
					cleanPlusOwnGrain.v[i] = gpu1.outputClean.v[i] + f1.ownGrain.v[i];
				}
				const double cleanPurityErr = MaxAbsDiffRect(gpu1.outputClean, expectedClean, f1.active);
				Assert::IsTrue(cleanPurityErr <= 1e-4,
					FormatMsg("outputClean contaminated by Layer-4 add-back: err=%.6f", cleanPurityErr).c_str());
				const double guardAddBackPeak = MaxAbsDiffRect(gpu1.outputY, cleanPlusOwnGrain, f1.active);
				Assert::IsTrue(guardAddBackPeak > 0.05,
					FormatMsg("Layer-4 TdGuardPort add-back on outputY too small (vacuous): peak=%.6f", guardAddBackPeak).c_str());

				// ---- NEGATIVE CONTROL (a): No-op receivedY differs substantially from CPU reference (> 2.0 codes) ----
				const double noopDiff = MaxAbsDiffRect(f1.receivedY, cpu1.outputY, f1.active);
				Assert::IsTrue(noopDiff > 2.0,
					FormatMsg("Negative control failed: no-op receivedY diff=%.4f <= 2.0 codes (parity vacuous)", noopDiff).c_str());

				// ---- NEGATIVE CONTROL (b): Naive un-gated temporal average smears fast object, bleeds into Overlay,
				//      and corrupts letterbox bars on the EXACT SAME input! ----
				const TdV2Plane naivePrev = NaiveUngatedWarpWholeFrame(f1.prevClean, -camDx, -camDy);
				const TdV2Plane naiveNext = NaiveUngatedWarpWholeFrame(f1.nextClean, +camDx, +camDy);
				TdV2Plane naiveAvg(f1.w, f1.h, 0.0);
				for (size_t i = 0; i < naiveAvg.v.size(); ++i)
					naiveAvg.v[i] = (f1.receivedY.v[i] + naivePrev.v[i] + naiveNext.v[i]) / 3.0;

				const double naiveObjSmear = MaxAbsDiffRect(naiveAvg, f1.curClean, objRect);
				const double naiveOverlayBleed = MaxAbsDiffRect(naiveAvg, f1.receivedY, overlayRect);
				const double naiveBarCorrupt = (std::max)(
					MaxAbsDiffRect(naiveAvg, f1.receivedY, ActiveRect{ 0, 0, f1.w, f1.active.y0 }),
					MaxAbsDiffRect(naiveAvg, f1.receivedY, ActiveRect{ 0, f1.active.y1, f1.w, f1.h }));

				Assert::IsTrue(naiveObjSmear > 15.0,
					FormatMsg("Negative control failed: naive avg fast-object smear=%.2f <= 15.0", naiveObjSmear).c_str());
				Assert::IsTrue(naiveOverlayBleed > 50.0,
					FormatMsg("Negative control failed: naive avg Overlay bleed=%.2f <= 50.0", naiveOverlayBleed).c_str());
				Assert::IsTrue(naiveBarCorrupt > 20.0,
					FormatMsg("Negative control failed: naive avg bar corruption=%.2f <= 20.0", naiveBarCorrupt).c_str());
			}

			// ---- Frame 2: transformIdentified8x8 = true, ResidualMode::Cell, 2 POCS iterations + Carry ----
			ComplexSceneBundle f2 = BuildComplexFrame(2, camDx, camDy, /*stampSpecialRegions=*/true);
			TdV2Plane gpuCellOutY;
			{
				FrameProcessInput in2 = MakeFrameInput(f2, 2, /*withPeaks=*/true, /*transformIdentified8x8=*/true);
				const FrameProcessResult cpu2 = cpuEng.ProcessFrame(in2, &cpuSi);
				const GpuProcessResult gpu2 = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in2, nullptr, &gpuSi);

				AssertCpuGpuFrameParity(cpu2, gpu2, f2.curClean, f2.receivedY, f2.active, "Frame2-8x8CellPocs2");
				Assert::IsTrue(gpu2.carryUsed, L"Frame 2 must use carry-forward");
				Assert::AreEqual(0.0, MaxAbsPlane(gpu2.tdDelta, ActiveRect{ 0, 16, 16, 32 }), L"Frame 2 Overlay delta must be 0");
				gpuCellOutY = gpu2.outputY;
			}

			// ---- Frame 3: transformIdentified8x8 = true, ResidualMode::Strict, 2 POCS iterations + Carry ----
			{
				cfg.residualMode = ResidualMode::Strict;
				cpuEng.SetConfig(cfg);
				gpuGuard.engine.SetConfig(cfg);

				ComplexSceneBundle f3 = BuildComplexFrame(3, camDx, camDy, /*stampSpecialRegions=*/true);
				FrameProcessInput in3 = MakeFrameInput(f3, 3, /*withPeaks=*/true, /*transformIdentified8x8=*/true);
				const FrameProcessResult cpu3 = cpuEng.ProcessFrame(in3, &cpuSi);
				const GpuProcessResult gpu3 = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in3, nullptr, &gpuSi);

				AssertCpuGpuFrameParity(cpu3, gpu3, f3.curClean, f3.receivedY, f3.active, "Frame3-8x8StrictPocs2");
				Assert::IsTrue(gpu3.carryUsed, L"Frame 3 STRICT must use carry-forward");
				Assert::AreEqual(0.0, MaxAbsPlane(gpu3.tdDelta, ActiveRect{ 0, 16, 16, 32 }), L"Frame 3 STRICT Overlay delta must be 0");
			}

			// ---- Side-by-side non-vacuity check: STRICT vs CELL produce genuinely distinct GPU outputs on identical input ----
			{
				Config cfgCell = MakePreset(Preset::Reference, Mode::On);
				cfgCell.enableLongAnchor = false;
				cfgCell.residualMode = ResidualMode::Cell;
				cfgCell.cellProjIterations = 2;
				cfgCell.pixelBoundKappa = 3.0;
				cfgCell.enableJointCrossBandBound = false;
				cfgCell.enableA2eEmpiricalPrior = false;
				cfgCell.enableEmpiricalBayesShrinkage = false;
				cfgCell.enableBandDependentPool = false;

				Config cfgStrict = cfgCell;
				cfgStrict.residualMode = ResidualMode::Strict;

				GpuEngineGuard gCell(ctx.gpu, cfgCell);
				GpuEngineGuard gStrict(ctx.gpu, cfgStrict);
				FrameProcessInput inSame = MakeFrameInput(f2, 20, /*withPeaks=*/true, /*transformIdentified8x8=*/true);
				inSame.codecModelPb = &f2.prevClean; // Explicit Field-B P_B required under Owner H-1 / TD-U3 for 8x8 DCT POCS!

				const GpuProcessResult rCell = gCell.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inSame, nullptr, nullptr);
				const GpuProcessResult rStrict = gStrict.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inSame, nullptr, nullptr);
				Assert::IsTrue(rCell.succeeded && rStrict.succeeded, L"Side-by-side CELL/STRICT failed");
				const double modeDiff = MaxAbsDiffRect(rCell.outputY, rStrict.outputY, f2.active);
				Assert::IsTrue(modeDiff > 0.1,
					FormatMsg("STRICT vs CELL GPU diff=%.6f <= 0.1 (mode switch vacuous)", modeDiff).c_str());
			}

			// ---- Frame 4: Scene Cut / Span Invalid -> Carry Reset ----
			{
				ComplexSceneBundle f4 = BuildComplexFrame(4, camDx, camDy, /*stampSpecialRegions=*/true);
				FrameProcessInput in4 = MakeFrameInput(f4, 4, /*withPeaks=*/true, /*transformIdentified8x8=*/false, /*isCut=*/true);
				const FrameProcessResult cpu4 = cpuEng.ProcessFrame(in4, &cpuSi);
				const GpuProcessResult gpu4 = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in4, nullptr, &gpuSi);

				Assert::IsTrue(gpu4.succeeded, L"Frame 4 cut frame failed on GPU");
				Assert::IsTrue(cpu4.carryReset && gpu4.carryReset, L"Frame 4 cut must set carryReset == true");
				Assert::IsFalse(cpu4.carryUsed || gpu4.carryUsed, L"Frame 4 cut must NOT use carry");
				Assert::AreEqual(static_cast<size_t>(0), gpu4.activeRefCount, L"Frame 4 cut must fuse 0 refs");
				Assert::AreEqual(0.0, MaxAbsDiffFull(gpu4.outputY, f4.receivedY), L"Frame 4 cut outputY must be bit-exact receivedY");
				Assert::AreEqual(0.0, MaxAbsDiffFull(gpu4.outputClean, f4.curClean), L"Frame 4 cut outputClean must equal curClean");
			}
			ctx.AssertCleanLog("GpuMatchesCpuReferenceWithin1e3CodeAcrossPanObjectLetterboxStrictAndCell");
		}

		// =========================================================================
		// 2. GPU Chroma Delta Apply vs CPU TD-S4 across 4:2:0->4:2:2 (Left/Type2)
		//    and 4:2:0->RGB 4:4:4 (BT.709/BT.2020) preserving BTB/WTW & zero-delta
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuChromaDeltaApplyMatchesCpuTdS4OnYuvAndRgbPreservingBtbWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuChromaDeltaApplyMatchesCpuTdS4OnYuvAndRgbPreservingBtbWtw)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();
			GpuEngineGuard gpuGuard(ctx.gpu, MakePreset(Preset::Reference, Mode::On));

			const int lumaW = 64;
			const int lumaH = 64;
			const ActiveRect active{ 0, 4, 64, 60 }; // Letterbox bars at y < 4 and y >= 60

			// Coded 4:2:0 deltas (32 x 32):
			// - Left half (cx in [0, 12)) inside active rect has sharp vertical step edge at cy = 15 + smooth variation
			// - Right half (cx in [16, 32)) is strictly 0.0 so delivered dx >= 36 (RGB) / dx >= 18 (4:2:2) is exact zero-delta!
			const int cW = 32;
			const int cH = 32;
			TdV2Plane codedDeltaCb(cW, cH, 0.0);
			TdV2Plane codedDeltaCr(cW, cH, 0.0);
			for (int cy = 2; cy < 30; ++cy)
			{
				for (int cx = 0; cx < 12; ++cx)
				{
					const double stepCb = (cy < 15) ? -14.0 : +16.0;
					const double stepCr = (cy < 15) ? +12.0 : -15.0;
					codedDeltaCb.at(cx, cy) = stepCb + 3.5 * std::sin(2.0 * kPi * cx / 11.0);
					codedDeltaCr.at(cx, cy) = stepCr + 3.0 * std::cos(2.0 * kPi * cx / 9.0);
				}
			}

			// ---- Part A: Coded 4:2:0 -> Delivered 4:2:2 (Left AND TopLeftType2 siting) ----
			const int dW422 = 32;
			const int dH422 = 64;
			TdV2Plane delivCb422(dW422, dH422, 512.0);
			TdV2Plane delivCr422(dW422, dH422, 512.0);
			for (int y = 0; y < dH422; ++y)
			{
				for (int x = 0; x < dW422; ++x)
				{
					// FP32-exact delivered video samples so RG32F upload round-trips bit-exact on zero-delta passthrough.
					delivCb422.at(x, y) = static_cast<double>(static_cast<float>(
						480.0 + 40.0 * std::sin(2.0 * kPi * x / 19.0) + 15.0 * std::cos(2.0 * kPi * y / 23.0)));
					delivCr422.at(x, y) = static_cast<double>(static_cast<float>(
						530.0 - 35.0 * std::cos(2.0 * kPi * x / 17.0) + 18.0 * std::sin(2.0 * kPi * y / 29.0)));
				}
			}

			TdV2Plane cpuDeltaCbLeft422, cpuDeltaCbType2422;
			for (const SitingSpec& siting : { SitingSpec::Left(), SitingSpec::TopLeftType2() })
			{
				ChromaGpuApplyInput gIn;
				gIn.lumaW = lumaW;
				gIn.lumaH = lumaH;
				gIn.deliveredFormat = DeliveredChromaFormat::Yuv422;
				gIn.codedSubsampling = ChromaSubsampling::Yuv420;
				gIn.siting = siting;
				gIn.activeRect = active;
				gIn.deliveredCb = delivCb422;
				gIn.deliveredCr = delivCr422;
				gIn.codedDeltaCb = codedDeltaCb;
				gIn.codedDeltaCr = codedDeltaCr;

				StandInRegistry ch422Si;
				const ChromaGpuApplyResult gRes = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, gIn, &ch422Si);
				Assert::IsTrue(gRes.succeeded, L"ApplyChromaDeltaGpu YUV 4:2:2 failed");
				Assert::AreEqual(1, gRes.dispatchCount, L"ApplyChromaDeltaGpu YUV must issue exactly 1 dispatch");
				Assert::AreEqual(static_cast<size_t>(0u), gRes.nonFinitePixels, L"Clean 4:2:2 apply must have 0 nonFinitePixels");
				Assert::IsTrue(gRes.borderBilinearPixels > 0u, L"4:2:0->4:2:2 active border must report borderBilinearPixels > 0");
				Assert::IsTrue(ch422Si.IsActive(StandInKind::BorderBilinearFallback),
					L"4:2:0->4:2:2 active border must engage StandInKind::BorderBilinearFallback");

				const TdV2Plane cpuDeltaCb = UpsampleDeltaToDelivered(
					codedDeltaCb, lumaW, lumaH, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, siting, active);
				const TdV2Plane cpuDeltaCr = UpsampleDeltaToDelivered(
					codedDeltaCr, lumaW, lumaH, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv422, siting, active);
				TdV2Plane cpuOutCb = delivCb422;
				TdV2Plane cpuOutCr = delivCr422;
				for (size_t i = 0; i < cpuOutCb.v.size(); ++i)
				{
					if (cpuDeltaCb.v[i] != 0.0) cpuOutCb.v[i] += cpuDeltaCb.v[i];
					if (cpuDeltaCr.v[i] != 0.0) cpuOutCr.v[i] += cpuDeltaCr.v[i];
				}

				if (siting.shiftY == 0.0f) cpuDeltaCbLeft422 = cpuDeltaCb;
				else cpuDeltaCbType2422 = cpuDeltaCb;

				const double dCbErr = MaxAbsDiffFull(gRes.deliveredDeltaCb, cpuDeltaCb);
				const double dCrErr = MaxAbsDiffFull(gRes.deliveredDeltaCr, cpuDeltaCr);
				const double outCbErr = MaxAbsDiffFull(gRes.outCb, cpuOutCb);
				const double outCrErr = MaxAbsDiffFull(gRes.outCr, cpuOutCr);

				Assert::IsTrue(dCbErr <= kGpuCpuParityTol, FormatMsg("4:2:2 deltaCb |GPU-CPU|=%.6f", dCbErr).c_str());
				Assert::IsTrue(dCrErr <= kGpuCpuParityTol, FormatMsg("4:2:2 deltaCr |GPU-CPU|=%.6f", dCrErr).c_str());
				Assert::IsTrue(outCbErr <= kGpuCpuParityTol, FormatMsg("4:2:2 outCb |GPU-CPU|=%.6f", outCbErr).c_str());
				Assert::IsTrue(outCrErr <= kGpuCpuParityTol, FormatMsg("4:2:2 outCr |GPU-CPU|=%.6f", outCrErr).c_str());

				// Bit-exact passthrough on zero-delta active right region (x >= 18) and letterbox bars!
				const ActiveRect zeroRegion422{ 18, 4, dW422, 60 };
				Assert::AreEqual(0.0, MaxAbsPlane(gRes.deliveredDeltaCb, zeroRegion422), L"4:2:2 zero-delta region non-zero Cb");
				Assert::AreEqual(0.0, MaxAbsPlane(gRes.deliveredDeltaCr, zeroRegion422), L"4:2:2 zero-delta region non-zero Cr");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outCb, delivCb422, zeroRegion422), L"4:2:2 zero-delta outCb not bit-exact");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outCr, delivCr422, zeroRegion422), L"4:2:2 zero-delta outCr not bit-exact");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outCb, delivCb422, ActiveRect{ 0, 0, dW422, 4 }), L"4:2:2 top bar corrupted");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outCb, delivCb422, ActiveRect{ 0, 60, dW422, 64 }), L"4:2:2 bottom bar corrupted");
			}

			// ---- NEGATIVE CONTROL (Siting): Wrong-siting (Left vs TopLeftType2) creates > 5.0 code color fringing ----
			const double wrongSitingFringing = MaxAbsDiffRect(cpuDeltaCbLeft422, cpuDeltaCbType2422, ActiveRect{ 0, 4, 12, 60 });
			Assert::IsTrue(wrongSitingFringing > 5.0,
				FormatMsg("Negative control failed: wrong siting diff=%.4f <= 5.0 codes", wrongSitingFringing).c_str());

			// ---- Part B: Coded 4:2:0 -> Delivered RGB 4:4:4 (BT.709 & BT.2020) with explicit BTB (<64) and WTW (>940) ----
			TdV2Plane delivR(lumaW, lumaH, 500.0);
			TdV2Plane delivG(lumaW, lumaH, 500.0);
			TdV2Plane delivB(lumaW, lumaH, 500.0);
			for (int y = 0; y < lumaH; ++y)
			{
				for (int x = 0; x < lumaW; ++x)
				{
					if (y >= 6 && y < 20)
					{
						// Explicit BTB (< 64) across BOTH active-delta left half and zero-delta right half!
						delivR.at(x, y) = 24.0;
						delivG.at(x, y) = 30.0;
						delivB.at(x, y) = 36.0;
					}
					else if (y >= 40 && y < 56)
					{
						// Explicit WTW (> 940) across BOTH active-delta left half and zero-delta right half!
						delivR.at(x, y) = 982.0;
						delivG.at(x, y) = 994.0;
						delivB.at(x, y) = 1004.0;
					}
					else
					{
						delivR.at(x, y) = static_cast<double>(static_cast<float>(420.0 + 30.0 * std::sin(2.0 * kPi * x / 31.0)));
						delivG.at(x, y) = static_cast<double>(static_cast<float>(460.0 + 25.0 * std::cos(2.0 * kPi * y / 29.0)));
						delivB.at(x, y) = static_cast<double>(static_cast<float>(490.0 - 20.0 * std::sin(2.0 * kPi * (x + y) / 37.0)));
					}
				}
			}

			struct RgbCase { YCbCrMatrixSpec mat; SitingSpec siting; const char* name; };
			const RgbCase rgbCases[2] = {
				{ YCbCrMatrixSpec::Bt709(),  SitingSpec::Left(),         "BT.709-Left" },
				{ YCbCrMatrixSpec::Bt2020(), SitingSpec::TopLeftType2(), "BT.2020-Type2" }
			};

			for (const RgbCase& rc : rgbCases)
			{
				ChromaGpuApplyInput gIn;
				gIn.lumaW = lumaW;
				gIn.lumaH = lumaH;
				gIn.deliveredFormat = DeliveredChromaFormat::Rgb444;
				gIn.codedSubsampling = ChromaSubsampling::Yuv420;
				gIn.siting = rc.siting;
				gIn.activeRect = active;
				gIn.matrix = rc.mat;
				gIn.deliveredR = delivR;
				gIn.deliveredG = delivG;
				gIn.deliveredB = delivB;
				gIn.codedDeltaCb = codedDeltaCb;
				gIn.codedDeltaCr = codedDeltaCr;

				StandInRegistry chRgbSi;
				const ChromaGpuApplyResult gRes = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, gIn, &chRgbSi);
				Assert::IsTrue(gRes.succeeded, L"ApplyChromaDeltaGpu RGB 4:4:4 failed");
				Assert::AreEqual(1, gRes.dispatchCount, L"ApplyChromaDeltaGpu RGB must issue exactly 1 dispatch");
				Assert::AreEqual(static_cast<size_t>(0u), gRes.nonFinitePixels, L"Clean RGB apply must have 0 nonFinitePixels");
				Assert::IsTrue(gRes.borderBilinearPixels > 0u, L"4:2:0->RGB 4:4:4 active border must report borderBilinearPixels > 0");
				Assert::IsTrue(chRgbSi.IsActive(StandInKind::BorderBilinearFallback),
					L"4:2:0->RGB 4:4:4 active border must engage StandInKind::BorderBilinearFallback");

				const TdV2Plane cpuDeltaCb = UpsampleDeltaToDelivered(
					codedDeltaCb, lumaW, lumaH, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Rgb444, rc.siting, active);
				const TdV2Plane cpuDeltaCr = UpsampleDeltaToDelivered(
					codedDeltaCr, lumaW, lumaH, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Rgb444, rc.siting, active);

				TdV2Plane cpuOutR = delivR;
				TdV2Plane cpuOutG = delivG;
				TdV2Plane cpuOutB = delivB;
				for (int y = active.y0; y < active.y1; ++y)
				{
					for (int x = active.x0; x < active.x1; ++x)
					{
						Assert::IsTrue(rc.mat.ApplySignedChromaDeltaToRgb(
							delivR.at(x, y), delivG.at(x, y), delivB.at(x, y),
							cpuDeltaCb.at(x, y), cpuDeltaCr.at(x, y),
							cpuOutR.at(x, y), cpuOutG.at(x, y), cpuOutB.at(x, y), nullptr),
							L"CPU ApplySignedChromaDeltaToRgb failed unexpectedly");
					}
				}

				const double errR = MaxAbsDiffFull(gRes.outR, cpuOutR);
				const double errG = MaxAbsDiffFull(gRes.outG, cpuOutG);
				const double errB = MaxAbsDiffFull(gRes.outB, cpuOutB);
				const double errDcb = MaxAbsDiffFull(gRes.deliveredDeltaCb, cpuDeltaCb);
				const double errDcr = MaxAbsDiffFull(gRes.deliveredDeltaCr, cpuDeltaCr);

				Assert::IsTrue(errR <= kGpuCpuParityTol, FormatTagMsg(rc.name, "outR |GPU-CPU|=%.6f", errR).c_str());
				Assert::IsTrue(errG <= kGpuCpuParityTol, FormatTagMsg(rc.name, "outG |GPU-CPU|=%.6f", errG).c_str());
				Assert::IsTrue(errB <= kGpuCpuParityTol, FormatTagMsg(rc.name, "outB |GPU-CPU|=%.6f", errB).c_str());
				Assert::IsTrue(errDcb <= kGpuCpuParityTol, FormatTagMsg(rc.name, "delivDeltaCb |GPU-CPU|=%.6f", errDcb).c_str());
				Assert::IsTrue(errDcr <= kGpuCpuParityTol, FormatTagMsg(rc.name, "delivDeltaCr |GPU-CPU|=%.6f", errDcr).c_str());

				// Bit-exact passthrough on zero-delta active right region (x >= 36), including BTB & WTW pixels!
				const ActiveRect zeroRgbRect{ 36, 4, lumaW, 60 };
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outR, delivR, zeroRgbRect), L"RGB zero-delta outR not bit-exact");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outG, delivG, zeroRgbRect), L"RGB zero-delta outG not bit-exact");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outB, delivB, zeroRgbRect), L"RGB zero-delta outB not bit-exact");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outR, delivR, ActiveRect{ 0, 0, lumaW, 4 }), L"RGB top bar not bit-exact");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gRes.outR, delivR, ActiveRect{ 0, 60, lumaW, 64 }), L"RGB bottom bar not bit-exact");

				// Verify unclipped BTB (< 64) and WTW (> 940) are genuinely preserved on modified active-delta pixels too!
				Assert::IsTrue(gRes.outB.at(8, 10) < 55.0, L"BTB pixel was unexpectedly clipped on GPU");
				Assert::IsTrue(gRes.outB.at(8, 48) > 955.0, L"WTW pixel was unexpectedly clipped on GPU");

				// ---- NEGATIVE CONTROL (BTB/WTW): Naive [64, 940] RGB studio-range clamping corrupts BTB/WTW by > 25 codes! ----
				double maxClampCorrupt = 0.0;
				for (int y = active.y0; y < active.y1; ++y)
				{
					for (int x = active.x0; x < active.x1; ++x)
					{
						const double cR = (std::max)(64.0, (std::min)(940.0, cpuOutR.at(x, y)));
						const double cG = (std::max)(64.0, (std::min)(940.0, cpuOutG.at(x, y)));
						const double cB = (std::max)(64.0, (std::min)(940.0, cpuOutB.at(x, y)));
						maxClampCorrupt = (std::max)(maxClampCorrupt, std::fabs(cR - cpuOutR.at(x, y)));
						maxClampCorrupt = (std::max)(maxClampCorrupt, std::fabs(cG - cpuOutG.at(x, y)));
						maxClampCorrupt = (std::max)(maxClampCorrupt, std::fabs(cB - cpuOutB.at(x, y)));
					}
				}
				Assert::IsTrue(maxClampCorrupt > 25.0,
					FormatMsg("Negative control failed: studio clamp corruption=%.2f <= 25.0 codes", maxClampCorrupt).c_str());
			}

			// ---- Part C (M2): TD_IDENTITY_GRID == 1 Branch Coverage (4:2:0->4:2:0 YUV & 4:4:4->RGB 4:4:4) ----
			{
				// C1: 4:2:0 -> 4:2:0 YUV identity grid
				TdV2Plane delivCb420(cW, cH, 512.0);
				TdV2Plane delivCr420(cW, cH, 512.0);
				for (int y = 0; y < cH; ++y)
				{
					for (int x = 0; x < cW; ++x)
					{
						delivCb420.at(x, y) = static_cast<double>(static_cast<float>(500.0 + 30.0 * std::sin(2.0 * kPi * x / 13.0)));
						delivCr420.at(x, y) = static_cast<double>(static_cast<float>(520.0 - 25.0 * std::cos(2.0 * kPi * y / 11.0)));
					}
				}
				ChromaGpuApplyInput idYuvIn;
				idYuvIn.lumaW = lumaW;
				idYuvIn.lumaH = lumaH;
				idYuvIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
				idYuvIn.codedSubsampling = ChromaSubsampling::Yuv420;
				idYuvIn.siting = SitingSpec::Left();
				idYuvIn.activeRect = active;
				idYuvIn.deliveredCb = delivCb420;
				idYuvIn.deliveredCr = delivCr420;
				idYuvIn.codedDeltaCb = codedDeltaCb;
				idYuvIn.codedDeltaCr = codedDeltaCr;

				StandInRegistry idYuvSi;
				const ChromaGpuApplyResult idYuvRes = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, idYuvIn, &idYuvSi);
				Assert::IsTrue(idYuvRes.succeeded, L"Identity 4:2:0->4:2:0 GPU apply failed");
				Assert::AreEqual(1, idYuvRes.dispatchCount, L"Identity 4:2:0 must issue 1 dispatch");
				Assert::AreEqual(static_cast<size_t>(0u), idYuvRes.borderBilinearPixels, L"Identity grid must have 0 borderBilinearPixels");
				Assert::IsFalse(idYuvSi.IsActive(StandInKind::BorderBilinearFallback), L"Identity grid must NOT engage BorderBilinearFallback");

				TdV2Plane cpuOutCb420 = delivCb420;
				TdV2Plane cpuOutCr420 = delivCr420;
				for (int cy = 2; cy < 30; ++cy)
				{
					for (int cx = 0; cx < cW; ++cx)
					{
						if (codedDeltaCb.at(cx, cy) != 0.0) cpuOutCb420.at(cx, cy) += codedDeltaCb.at(cx, cy);
						if (codedDeltaCr.at(cx, cy) != 0.0) cpuOutCr420.at(cx, cy) += codedDeltaCr.at(cx, cy);
					}
				}
				Assert::IsTrue(MaxAbsDiffFull(idYuvRes.outCb, cpuOutCb420) <= kGpuCpuParityTol, L"Identity 4:2:0 outCb |GPU-CPU| > 1e-3");
				Assert::IsTrue(MaxAbsDiffFull(idYuvRes.outCr, cpuOutCr420) <= kGpuCpuParityTol, L"Identity 4:2:0 outCr |GPU-CPU| > 1e-3");
				Assert::AreEqual(0.0, MaxAbsDiffRect(idYuvRes.outCb, delivCb420, ActiveRect{ 16, 2, cW, 30 }), L"Identity 4:2:0 zero-delta not bit-exact");
				Assert::AreEqual(0.0, MaxAbsDiffRect(idYuvRes.outCb, delivCb420, ActiveRect{ 0, 0, cW, 2 }), L"Identity 4:2:0 top bar corrupted");
				Assert::AreEqual(0.0, MaxAbsDiffRect(idYuvRes.outCb, delivCb420, ActiveRect{ 0, 30, cW, 32 }), L"Identity 4:2:0 bottom bar corrupted");
				Assert::IsTrue(MaxAbsDiffRect(idYuvRes.outCb, delivCb420, ActiveRect{ 0, 2, 12, 30 }) > 5.0, L"Identity 4:2:0 active delta vacuous");

				// C2: 4:4:4 -> RGB 4:4:4 identity grid with BTB/WTW
				TdV2Plane codedDeltaCb444(lumaW, lumaH, 0.0);
				TdV2Plane codedDeltaCr444(lumaW, lumaH, 0.0);
				for (int y = active.y0; y < active.y1; ++y)
				{
					for (int x = 0; x < 24; ++x)
					{
						codedDeltaCb444.at(x, y) = (y < 32) ? -10.0 : +12.0;
						codedDeltaCr444.at(x, y) = (y < 32) ? +9.0 : -11.0;
					}
				}
				ChromaGpuApplyInput idRgbIn;
				idRgbIn.lumaW = lumaW;
				idRgbIn.lumaH = lumaH;
				idRgbIn.deliveredFormat = DeliveredChromaFormat::Rgb444;
				idRgbIn.codedSubsampling = ChromaSubsampling::Yuv444;
				idRgbIn.siting = SitingSpec::Center();
				idRgbIn.activeRect = active;
				idRgbIn.matrix = YCbCrMatrixSpec::Bt709();
				idRgbIn.deliveredR = delivR;
				idRgbIn.deliveredG = delivG;
				idRgbIn.deliveredB = delivB;
				idRgbIn.codedDeltaCb = codedDeltaCb444;
				idRgbIn.codedDeltaCr = codedDeltaCr444;

				StandInRegistry idRgbSi;
				const ChromaGpuApplyResult idRgbRes = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, idRgbIn, &idRgbSi);
				Assert::IsTrue(idRgbRes.succeeded, L"Identity 4:4:4->RGB GPU apply failed");
				Assert::AreEqual(1, idRgbRes.dispatchCount, L"Identity RGB must issue 1 dispatch");
				Assert::AreEqual(static_cast<size_t>(0u), idRgbRes.borderBilinearPixels, L"Identity RGB must have 0 borderBilinearPixels");
				Assert::IsFalse(idRgbSi.IsActive(StandInKind::BorderBilinearFallback), L"Identity RGB must NOT engage BorderBilinearFallback");

				TdV2Plane cpuIdR = delivR, cpuIdG = delivG, cpuIdB = delivB;
				for (int y = active.y0; y < active.y1; ++y)
				{
					for (int x = active.x0; x < active.x1; ++x)
					{
						Assert::IsTrue(idRgbIn.matrix.ApplySignedChromaDeltaToRgb(
							delivR.at(x, y), delivG.at(x, y), delivB.at(x, y),
							codedDeltaCb444.at(x, y), codedDeltaCr444.at(x, y),
							cpuIdR.at(x, y), cpuIdG.at(x, y), cpuIdB.at(x, y), nullptr));
					}
				}
				Assert::IsTrue(MaxAbsDiffFull(idRgbRes.outR, cpuIdR) <= kGpuCpuParityTol, L"Identity RGB outR |GPU-CPU| > 1e-3");
				Assert::IsTrue(MaxAbsDiffFull(idRgbRes.outG, cpuIdG) <= kGpuCpuParityTol, L"Identity RGB outG |GPU-CPU| > 1e-3");
				Assert::IsTrue(MaxAbsDiffFull(idRgbRes.outB, cpuIdB) <= kGpuCpuParityTol, L"Identity RGB outB |GPU-CPU| > 1e-3");
				Assert::AreEqual(0.0, MaxAbsDiffRect(idRgbRes.outR, delivR, ActiveRect{ 28, 4, lumaW, 60 }), L"Identity RGB zero-delta not bit-exact");
				Assert::AreEqual(0.0, MaxAbsDiffRect(idRgbRes.outR, delivR, ActiveRect{ 0, 0, lumaW, 4 }), L"Identity RGB top bar corrupted");
				Assert::IsTrue(idRgbRes.outB.at(8, 10) < 55.0 && idRgbRes.outB.at(8, 48) > 955.0, L"Identity RGB must preserve BTB/WTW");
			}

			// ---- Part D (H2): ApplyChromaDeltaGpu NaN/Inf, FP32 Overflow, Invalid Siting & Degenerate Matrix ----
			{
				const double kNaN = std::numeric_limits<double>::quiet_NaN();
				const double kPInf = std::numeric_limits<double>::infinity();

				// D1: NaN/+Inf in codedDeltaCb/Cr on BOTH YUV 4:2:0->4:2:2 AND RGB 4:2:0->4:4:4
				{
					TdV2Plane badCb = codedDeltaCb;
					TdV2Plane badCr = codedDeltaCr;
					badCb.at(4, 10) = kNaN;
					badCr.at(6, 12) = kPInf;

					ChromaGpuApplyInput yuvBad;
					yuvBad.lumaW = lumaW;
					yuvBad.lumaH = lumaH;
					yuvBad.deliveredFormat = DeliveredChromaFormat::Yuv422;
					yuvBad.codedSubsampling = ChromaSubsampling::Yuv420;
					yuvBad.siting = SitingSpec::Left();
					yuvBad.activeRect = active;
					yuvBad.deliveredCb = delivCb422;
					yuvBad.deliveredCr = delivCr422;
					yuvBad.codedDeltaCb = badCb;
					yuvBad.codedDeltaCr = badCr;

					StandInRegistry siY;
					const ChromaGpuApplyResult rY = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, yuvBad, &siY);
					Assert::IsTrue(rY.succeeded, L"H2 YUV codedDelta NaN/Inf must complete cleanly");
					AssertAllFinitePlane(rY.outCb, L"H2 YUV outCb must be 100% finite");
					AssertAllFinitePlane(rY.outCr, L"H2 YUV outCr must be 100% finite");
					AssertAllFinitePlane(rY.deliveredDeltaCb, L"H2 YUV deliveredDeltaCb must be 100% finite");
					AssertAllFinitePlane(rY.deliveredDeltaCr, L"H2 YUV deliveredDeltaCr must be 100% finite");
					Assert::IsTrue(rY.nonFinitePixels > 0u, L"H2 YUV codedDelta NaN/Inf must report nonFinitePixels > 0");
					Assert::IsTrue(siY.IsActive(StandInKind::NonFiniteClosure), L"H2 YUV codedDelta NaN/Inf must engage NonFiniteClosure");

					ChromaGpuApplyInput rgbBad;
					rgbBad.lumaW = lumaW;
					rgbBad.lumaH = lumaH;
					rgbBad.deliveredFormat = DeliveredChromaFormat::Rgb444;
					rgbBad.codedSubsampling = ChromaSubsampling::Yuv420;
					rgbBad.siting = SitingSpec::Left();
					rgbBad.activeRect = active;
					rgbBad.matrix = YCbCrMatrixSpec::Bt709();
					rgbBad.deliveredR = delivR;
					rgbBad.deliveredG = delivG;
					rgbBad.deliveredB = delivB;
					rgbBad.codedDeltaCb = badCb;
					rgbBad.codedDeltaCr = badCr;

					StandInRegistry siR;
					const ChromaGpuApplyResult rR = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbBad, &siR);
					Assert::IsTrue(rR.succeeded, L"H2 RGB codedDelta NaN/Inf must complete cleanly");
					AssertAllFinitePlane(rR.outR, L"H2 RGB outR must be 100% finite");
					AssertAllFinitePlane(rR.outG, L"H2 RGB outG must be 100% finite");
					AssertAllFinitePlane(rR.outB, L"H2 RGB outB must be 100% finite");
					Assert::IsTrue(rR.nonFinitePixels > 0u, L"H2 RGB codedDelta NaN/Inf must report nonFinitePixels > 0");
					Assert::IsTrue(siR.IsActive(StandInKind::NonFiniteClosure), L"H2 RGB codedDelta NaN/Inf must engage NonFiniteClosure");
				}

				// D2: RGB FP32 overflow (r = 3.4e38, large +dCr -> kR * dCr + r overflows FP32 max to +Inf)
				{
					const float kNearMaxF = 3.4e38f;
					const float kBigDeltaF = 1.0e38f;
					// Negative control: verify un-guarded FP32 overflows to +Inf! (volatile inputs avoid MSVC C4756 constant-fold warning)
					volatile float vNearMax = kNearMaxF;
					volatile float vBigDelta = kBigDeltaF;
					volatile float vKR709 = static_cast<float>(2.0 * (1.0 - YCbCrMatrixSpec::Bt709().kr));
					const float vOverflow = vNearMax + vKR709 * vBigDelta;
					Assert::IsFalse(std::isfinite(vOverflow),
						L"Negative control: un-guarded FP32 RGB add must overflow to +Inf");

					TdV2Plane ovfR = delivR;
					TdV2Plane ovfG = delivG;
					TdV2Plane ovfB = delivB;
					ovfR.at(10, 12) = static_cast<double>(kNearMaxF);
					TdV2Plane ovfDcb(lumaW, lumaH, 0.0);
					TdV2Plane ovfDcr(lumaW, lumaH, 0.0);
					ovfDcr.at(10, 12) = static_cast<double>(kBigDeltaF);

					ChromaGpuApplyInput rgbOvf;
					rgbOvf.lumaW = lumaW;
					rgbOvf.lumaH = lumaH;
					rgbOvf.deliveredFormat = DeliveredChromaFormat::Rgb444;
					rgbOvf.codedSubsampling = ChromaSubsampling::Yuv444;
					rgbOvf.siting = SitingSpec::Center();
					rgbOvf.activeRect = active;
					rgbOvf.matrix = YCbCrMatrixSpec::Bt709();
					rgbOvf.deliveredR = ovfR;
					rgbOvf.deliveredG = ovfG;
					rgbOvf.deliveredB = ovfB;
					rgbOvf.codedDeltaCb = ovfDcb;
					rgbOvf.codedDeltaCr = ovfDcr;

					StandInRegistry siOvf;
					const ChromaGpuApplyResult rOvf = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbOvf, &siOvf);
					Assert::IsTrue(rOvf.succeeded, L"H2 RGB FP32 overflow must complete cleanly");
					AssertAllFinitePlane(rOvf.outR, L"H2 RGB overflow outR must be 100% finite");
					AssertAllFinitePlane(rOvf.outG, L"H2 RGB overflow outG must be 100% finite");
					AssertAllFinitePlane(rOvf.outB, L"H2 RGB overflow outB must be 100% finite");
					Assert::AreEqual(static_cast<double>(kNearMaxF), rOvf.outR.at(10, 12),
						L"H2 RGB overflow must restore original finite R");
					Assert::AreEqual(ovfG.at(10, 12), rOvf.outG.at(10, 12),
						L"H2 RGB overflow must restore original finite G");
					Assert::AreEqual(ovfB.at(10, 12), rOvf.outB.at(10, 12),
						L"H2 RGB overflow must restore original finite B");
					Assert::AreEqual(0.0, rOvf.deliveredDeltaCr.at(10, 12), L"H2 RGB overflow must zero deltaCr");
					Assert::IsTrue(rOvf.nonFinitePixels > 0u, L"H2 RGB overflow must report nonFinitePixels > 0");
					Assert::IsTrue(siOvf.IsActive(StandInKind::NonFiniteClosure), L"H2 RGB overflow must engage NonFiniteClosure");
				}

				// D3: YUV FP32 overflow AND YUV non-finite deliveredCb
				{
					const float kNearMaxF = 3.4e38f;
					const float kBigDeltaF = 1.0e38f;
					TdV2Plane ovfCb(cW, cH, 512.0);
					TdV2Plane ovfCr(cW, cH, 512.0);
					ovfCb.at(6, 10) = static_cast<double>(kNearMaxF);
					TdV2Plane ovfDcb(cW, cH, 0.0);
					TdV2Plane ovfDcr(cW, cH, 0.0);
					ovfDcb.at(6, 10) = static_cast<double>(kBigDeltaF);

					ChromaGpuApplyInput yuvOvf;
					yuvOvf.lumaW = lumaW;
					yuvOvf.lumaH = lumaH;
					yuvOvf.deliveredFormat = DeliveredChromaFormat::Yuv420;
					yuvOvf.codedSubsampling = ChromaSubsampling::Yuv420;
					yuvOvf.siting = SitingSpec::Left();
					yuvOvf.activeRect = active;
					yuvOvf.deliveredCb = ovfCb;
					yuvOvf.deliveredCr = ovfCr;
					yuvOvf.codedDeltaCb = ovfDcb;
					yuvOvf.codedDeltaCr = ovfDcr;

					StandInRegistry siYOvf;
					const ChromaGpuApplyResult rYOvf = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, yuvOvf, &siYOvf);
					Assert::IsTrue(rYOvf.succeeded, L"H2 YUV FP32 overflow must complete cleanly");
					AssertAllFinitePlane(rYOvf.outCb, L"H2 YUV overflow outCb must be 100% finite");
					AssertAllFinitePlane(rYOvf.outCr, L"H2 YUV overflow outCr must be 100% finite");
					Assert::AreEqual(static_cast<double>(kNearMaxF), rYOvf.outCb.at(6, 10),
						L"H2 YUV overflow must restore finite deliveredCb");
					Assert::IsTrue(rYOvf.nonFinitePixels > 0u, L"H2 YUV overflow must report nonFinitePixels > 0");
					Assert::IsTrue(siYOvf.IsActive(StandInKind::NonFiniteClosure), L"H2 YUV overflow must engage NonFiniteClosure");

					// Non-finite deliveredCb (NaN) -> closed cleanly without propagating NaN/Inf!
					TdV2Plane nanDelivCb(cW, cH, 512.0);
					nanDelivCb.at(8, 12) = kNaN;
					ChromaGpuApplyInput yuvNanDeliv = yuvOvf;
					yuvNanDeliv.deliveredCb = nanDelivCb;
					yuvNanDeliv.codedDeltaCb = codedDeltaCb;
					yuvNanDeliv.codedDeltaCr = codedDeltaCr;
					StandInRegistry siYNan;
					const ChromaGpuApplyResult rYNan = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, yuvNanDeliv, &siYNan);
					Assert::IsTrue(rYNan.succeeded, L"H2 YUV non-finite deliveredCb must complete cleanly");
					AssertAllFinitePlane(rYNan.outCb, L"H2 YUV non-finite deliveredCb must not propagate NaN into outCb");
					AssertAllFinitePlane(rYNan.outCr, L"H2 YUV non-finite deliveredCb must not propagate NaN into outCr");
					Assert::AreEqual(0.0, rYNan.outCb.at(8, 12), L"H2 YUV non-finite deliveredCb pixel must close to 0.0");
					Assert::AreEqual(0.0, rYNan.deliveredDeltaCb.at(8, 12), L"H2 YUV non-finite deliveredCb delta must be 0.0");
					Assert::IsTrue(rYNan.nonFinitePixels > 0u, L"H2 YUV non-finite deliveredCb must count nonFinitePixels > 0");
					Assert::IsTrue(siYNan.IsActive(StandInKind::NonFiniteClosure),
						L"H2 YUV non-finite deliveredCb must engage NonFiniteClosure");
				}

				// D3b (M-NEW-1): RGB non-finite deliveredR at active-delta pixel, zero-delta pixel, AND u_all_zero_delta!
				{
					// Negative control (Rule 3): un-guarded RGB addition/passthrough propagates NaN/+Inf.
					volatile float vNanR = static_cast<float>(kNaN);
					volatile float vZeroDelta = 0.0f;
					volatile float vActiveDelta = 5.0f;
					Assert::IsFalse(std::isfinite(static_cast<float>(vNanR + vZeroDelta)),
						L"Negative control: un-guarded NaN deliveredR + 0.0 must remain NaN");
					Assert::IsFalse(std::isfinite(static_cast<float>(vNanR + vActiveDelta)),
						L"Negative control: un-guarded NaN deliveredR + active delta must remain NaN");

					// Case 1: Active-delta R(8,12)=NaN, zero-delta R(48,24)=+Inf, G(12,16)=NaN, B(14,18)=-Inf,
					//         and letterbox bar (outside ActiveRect y=1<4) R(10,1)=NaN on mixed delta plane (LOW-3).
					TdV2Plane nanDelivR = delivR;
					TdV2Plane nanDelivG = delivG;
					TdV2Plane nanDelivB = delivB;
					nanDelivR.at(8, 12) = kNaN;
					nanDelivR.at(48, 24) = kPInf;
					nanDelivG.at(12, 16) = kNaN;
					nanDelivB.at(14, 18) = -kPInf;
					nanDelivR.at(10, 1) = kNaN;

					ChromaGpuApplyInput rgbNanDeliv;
					rgbNanDeliv.lumaW = lumaW;
					rgbNanDeliv.lumaH = lumaH;
					rgbNanDeliv.deliveredFormat = DeliveredChromaFormat::Rgb444;
					rgbNanDeliv.codedSubsampling = ChromaSubsampling::Yuv420;
					rgbNanDeliv.siting = SitingSpec::Left();
					rgbNanDeliv.activeRect = active;
					rgbNanDeliv.matrix = YCbCrMatrixSpec::Bt709();
					rgbNanDeliv.deliveredR = nanDelivR;
					rgbNanDeliv.deliveredG = nanDelivG;
					rgbNanDeliv.deliveredB = nanDelivB;
					rgbNanDeliv.codedDeltaCb = codedDeltaCb;
					rgbNanDeliv.codedDeltaCr = codedDeltaCr;

					StandInRegistry siRgbNan;
					const ChromaGpuApplyResult rRgbNan = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbNanDeliv, &siRgbNan);
					Assert::IsTrue(rRgbNan.succeeded, L"M-NEW-1 RGB non-finite deliveredRGB must complete cleanly");
					Assert::AreEqual(1, rRgbNan.dispatchCount, L"M-NEW-1 RGB non-finite deliveredRGB must issue 1 dispatch");
					AssertAllFinitePlane(rRgbNan.outR, L"M-NEW-1 RGB non-finite deliveredRGB must not propagate NaN into outR");
					AssertAllFinitePlane(rRgbNan.outG, L"M-NEW-1 RGB non-finite deliveredRGB must keep outG finite");
					AssertAllFinitePlane(rRgbNan.outB, L"M-NEW-1 RGB non-finite deliveredRGB must keep outB finite");
					AssertAllFinitePlane(rRgbNan.deliveredDeltaCb, L"M-NEW-1 RGB deliveredDeltaCb must be finite");
					AssertAllFinitePlane(rRgbNan.deliveredDeltaCr, L"M-NEW-1 RGB deliveredDeltaCr must be finite");

					// Active-delta pixel (8, 12): non-finite R closed to 0.0, finite G/B preserved, deliveredDelta zeroed.
					Assert::AreEqual(0.0, rRgbNan.outR.at(8, 12), L"M-NEW-1 RGB active-delta NaN deliveredR must close to 0.0");
					Assert::AreEqual(delivG.at(8, 12), rRgbNan.outG.at(8, 12), 1e-5, L"M-NEW-1 RGB active-delta finite G must be preserved");
					Assert::AreEqual(delivB.at(8, 12), rRgbNan.outB.at(8, 12), 1e-5, L"M-NEW-1 RGB active-delta finite B must be preserved");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCb.at(8, 12), L"M-NEW-1 RGB active-delta NaN pixel must zero deliveredDeltaCb");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCr.at(8, 12), L"M-NEW-1 RGB active-delta NaN pixel must zero deliveredDeltaCr");

					// Zero-delta region pixel (48, 24): non-finite +Inf R closed to 0.0, finite G/B preserved, delta zeroed.
					Assert::AreEqual(0.0, rRgbNan.outR.at(48, 24), L"M-NEW-1 RGB zero-delta +Inf deliveredR must close to 0.0");
					Assert::AreEqual(delivG.at(48, 24), rRgbNan.outG.at(48, 24), 1e-5, L"M-NEW-1 RGB zero-delta finite G must be preserved");
					Assert::AreEqual(delivB.at(48, 24), rRgbNan.outB.at(48, 24), 1e-5, L"M-NEW-1 RGB zero-delta finite B must be preserved");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCb.at(48, 24), L"M-NEW-1 RGB zero-delta +Inf pixel must zero deliveredDeltaCb");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCr.at(48, 24), L"M-NEW-1 RGB zero-delta +Inf pixel must zero deliveredDeltaCr");

					// Full channel symmetry (LOW-3): deliveredG(12, 16)=NaN and deliveredB(14, 18)=-Inf closed cleanly.
					Assert::AreEqual(delivR.at(12, 16), rRgbNan.outR.at(12, 16), 1e-5, L"LOW-3 RGB NaN deliveredG must preserve finite R");
					Assert::AreEqual(0.0, rRgbNan.outG.at(12, 16), L"LOW-3 RGB NaN deliveredG must close G to 0.0");
					Assert::AreEqual(delivB.at(12, 16), rRgbNan.outB.at(12, 16), 1e-5, L"LOW-3 RGB NaN deliveredG must preserve finite B");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCb.at(12, 16), L"LOW-3 RGB NaN deliveredG must zero deliveredDeltaCb");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCr.at(12, 16), L"LOW-3 RGB NaN deliveredG must zero deliveredDeltaCr");

					Assert::AreEqual(delivR.at(14, 18), rRgbNan.outR.at(14, 18), 1e-5, L"LOW-3 RGB -Inf deliveredB must preserve finite R");
					Assert::AreEqual(delivG.at(14, 18), rRgbNan.outG.at(14, 18), 1e-5, L"LOW-3 RGB -Inf deliveredB must preserve finite G");
					Assert::AreEqual(0.0, rRgbNan.outB.at(14, 18), L"LOW-3 RGB -Inf deliveredB must close B to 0.0");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCb.at(14, 18), L"LOW-3 RGB -Inf deliveredB must zero deliveredDeltaCb");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCr.at(14, 18), L"LOW-3 RGB -Inf deliveredB must zero deliveredDeltaCr");

					// Letterbox bar pixel outside ActiveRect (10, 1): NaN deliveredR closed cleanly to 0.0 with finite G/B preserved.
					Assert::AreEqual(0.0, rRgbNan.outR.at(10, 1), L"LOW-3 RGB letterbox bar NaN deliveredR must close to 0.0");
					Assert::AreEqual(delivG.at(10, 1), rRgbNan.outG.at(10, 1), 1e-5, L"LOW-3 RGB letterbox bar finite G must be preserved");
					Assert::AreEqual(delivB.at(10, 1), rRgbNan.outB.at(10, 1), 1e-5, L"LOW-3 RGB letterbox bar finite B must be preserved");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCb.at(10, 1), L"LOW-3 RGB letterbox bar NaN must zero deliveredDeltaCb");
					Assert::AreEqual(0.0, rRgbNan.deliveredDeltaCr.at(10, 1), L"LOW-3 RGB letterbox bar NaN must zero deliveredDeltaCr");

					Assert::AreEqual(static_cast<size_t>(5u), rRgbNan.nonFinitePixels,
						L"M-NEW-1/LOW-3 RGB mixed-delta non-finite deliveredRGB + bar must report exact nonFinitePixels == 5");
					Assert::IsTrue(siRgbNan.IsActive(StandInKind::NonFiniteClosure),
						L"M-NEW-1/LOW-3 RGB mixed-delta non-finite deliveredRGB must engage NonFiniteClosure");

					// Case 2: u_all_zero_delta == 1.0 (entire codedDeltaCb/Cr plane strictly 0.0) with NaN deliveredR at (20, 20).
					TdV2Plane nanDelivRAllZero = delivR;
					nanDelivRAllZero.at(20, 20) = kNaN;
					ChromaGpuApplyInput rgbAllZeroNan = rgbNanDeliv;
					rgbAllZeroNan.deliveredR = nanDelivRAllZero;
					rgbAllZeroNan.deliveredG = delivG;
					rgbAllZeroNan.deliveredB = delivB;
					rgbAllZeroNan.codedDeltaCb = TdV2Plane(cW, cH, 0.0);
					rgbAllZeroNan.codedDeltaCr = TdV2Plane(cW, cH, 0.0);

					StandInRegistry siRgbZeroNan;
					const ChromaGpuApplyResult rRgbZeroNan = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbAllZeroNan, &siRgbZeroNan);
					Assert::IsTrue(rRgbZeroNan.succeeded, L"M-NEW-1 RGB u_all_zero_delta non-finite deliveredR must complete cleanly");
					Assert::AreEqual(1, rRgbZeroNan.dispatchCount, L"M-NEW-1 RGB u_all_zero_delta must issue 1 dispatch");
					AssertAllFinitePlane(rRgbZeroNan.outR, L"M-NEW-1 RGB u_all_zero_delta outR must be 100% finite");
					AssertAllFinitePlane(rRgbZeroNan.outG, L"M-NEW-1 RGB u_all_zero_delta outG must be 100% finite");
					AssertAllFinitePlane(rRgbZeroNan.outB, L"M-NEW-1 RGB u_all_zero_delta outB must be 100% finite");
					Assert::AreEqual(0.0, rRgbZeroNan.outR.at(20, 20), L"M-NEW-1 RGB u_all_zero_delta NaN deliveredR must close to 0.0");
					Assert::AreEqual(delivG.at(20, 20), rRgbZeroNan.outG.at(20, 20), 1e-5, L"M-NEW-1 RGB u_all_zero_delta finite G must be preserved");
					Assert::AreEqual(delivB.at(20, 20), rRgbZeroNan.outB.at(20, 20), 1e-5, L"M-NEW-1 RGB u_all_zero_delta finite B must be preserved");
					Assert::AreEqual(0.0, rRgbZeroNan.deliveredDeltaCb.at(20, 20), L"M-NEW-1 RGB u_all_zero_delta must zero deliveredDeltaCb");
					Assert::AreEqual(0.0, rRgbZeroNan.deliveredDeltaCr.at(20, 20), L"M-NEW-1 RGB u_all_zero_delta must zero deliveredDeltaCr");
					Assert::AreEqual(static_cast<size_t>(1u), rRgbZeroNan.nonFinitePixels,
						L"M-NEW-1 RGB u_all_zero_delta NaN deliveredR must report nonFinitePixels == 1");
					Assert::IsTrue(siRgbZeroNan.IsActive(StandInKind::NonFiniteClosure),
						L"M-NEW-1 RGB u_all_zero_delta NaN deliveredR must engage NonFiniteClosure");
					// Unaffected finite neighbor stays bit-exact passthrough under u_all_zero_delta.
					Assert::AreEqual(delivR.at(10, 10), rRgbZeroNan.outR.at(10, 10), L"M-NEW-1 RGB u_all_zero_delta finite pixel R must pass through bit-exact");
					Assert::AreEqual(delivG.at(10, 10), rRgbZeroNan.outG.at(10, 10), L"M-NEW-1 RGB u_all_zero_delta finite pixel G must pass through bit-exact");
					Assert::AreEqual(delivB.at(10, 10), rRgbZeroNan.outB.at(10, 10), L"M-NEW-1 RGB u_all_zero_delta finite pixel B must pass through bit-exact");
				}

				// D4: Non-finite siting.shiftX / shiftY -> fails closed visibly with NonFiniteClosure!
				{
					ChromaGpuApplyInput badSiting;
					badSiting.lumaW = lumaW;
					badSiting.lumaH = lumaH;
					badSiting.deliveredFormat = DeliveredChromaFormat::Yuv422;
					badSiting.codedSubsampling = ChromaSubsampling::Yuv420;
					badSiting.siting = { static_cast<float>(kNaN), 0.0f };
					badSiting.activeRect = active;
					badSiting.deliveredCb = delivCb422;
					badSiting.deliveredCr = delivCr422;
					badSiting.codedDeltaCb = codedDeltaCb;
					badSiting.codedDeltaCr = codedDeltaCr;

					StandInRegistry siSit;
					const uint64_t failsBefore = gpuGuard.engine.Failures();
					const ChromaGpuApplyResult rSit = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, badSiting, &siSit);
					Assert::IsFalse(rSit.succeeded, L"H2 non-finite siting.shiftX must fail closed");
					Assert::IsFalse(rSit.lastError.empty(), L"H2 non-finite siting.shiftX must set lastError");
					Assert::AreEqual(failsBefore + 1u, gpuGuard.engine.Failures(), L"H2 invalid siting must increment Failures()");
					Assert::IsTrue(siSit.IsActive(StandInKind::NonFiniteClosure), L"H2 invalid siting must engage NonFiniteClosure");
				}

				// D5: Degenerate matrix.kg <= 0 -> fails closed visibly with NonFiniteClosure!
				for (double badKg : { 0.0, -0.25 })
				{
					ChromaGpuApplyInput badMat;
					badMat.lumaW = lumaW;
					badMat.lumaH = lumaH;
					badMat.deliveredFormat = DeliveredChromaFormat::Rgb444;
					badMat.codedSubsampling = ChromaSubsampling::Yuv420;
					badMat.siting = SitingSpec::Left();
					badMat.activeRect = active;
					badMat.matrix = YCbCrMatrixSpec::Bt709();
					badMat.matrix.kg = badKg;
					badMat.deliveredR = delivR;
					badMat.deliveredG = delivG;
					badMat.deliveredB = delivB;
					badMat.codedDeltaCb = codedDeltaCb;
					badMat.codedDeltaCr = codedDeltaCr;

					StandInRegistry siMat;
					const uint64_t failsBefore = gpuGuard.engine.Failures();
					const ChromaGpuApplyResult rMat = gpuGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, badMat, &siMat);
					Assert::IsFalse(rMat.succeeded, L"H2 degenerate matrix.kg<=0 must fail closed");
					Assert::IsFalse(rMat.lastError.empty(), L"H2 degenerate matrix.kg<=0 must set lastError");
					Assert::AreEqual(failsBefore + 1u, gpuGuard.engine.Failures(), L"H2 degenerate matrix must increment Failures()");
					Assert::IsTrue(siMat.IsActive(StandInKind::NonFiniteClosure), L"H2 degenerate matrix must engage NonFiniteClosure");
				}
			}
			ctx.AssertCleanLog("GpuChromaDeltaApplyMatchesCpuTdS4OnYuvAndRgbPreservingBtbWtw");
		}

		// =========================================================================
		// 3. ScratchArena Shortage, VRAM User Declaration & Absent/Invalid Inputs
		//    Fail Visibly Without Silent Fallback
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ScratchArenaShortageAndAbsentInputsFailVisiblyWithoutSilentFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ScratchArenaShortageAndAbsentInputsFailVisiblyWithoutSilentFallback)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			const int w = 64;
			const int h = 64;
			const uint64_t estBytes = TdV2GpuEngine::EstimatedVramBytes(w, h);
			Assert::IsTrue(estBytes > 0u, L"EstimatedVramBytes(64,64) must be > 0");
			Assert::AreEqual(static_cast<uint64_t>(0u), TdV2GpuEngine::EstimatedVramBytes(0, 64), L"EstimatedVramBytes(0,64) must be 0");

			// Verify MakeVramUser contract under VpSkeleton::kUserTemporalDetail.
			const VpSkeleton::VramUser vUser = TdV2GpuEngine::MakeVramUser(w, h);
			Assert::AreEqual(static_cast<int>(VpSkeleton::kUserTemporalDetail), static_cast<int>(vUser.id),
				L"MakeVramUser id must be kUserTemporalDetail");
			Assert::AreEqual(static_cast<int>(VpSkeleton::Tier::T1), static_cast<int>(vUser.tier),
				L"MakeVramUser tier must be Tier::T1");
			const uint64_t estPersistentBytes = TdV2GpuEngine::EstimatedPersistentVramBytes(w, h);
			const uint64_t estScratchBytes = TdV2GpuEngine::EstimatedScratchVramBytes(w, h);
			Assert::IsTrue(vUser.levels.size() >= 2u, L"MakeVramUser must declare full level + shed-to-0 level");
			Assert::AreEqual(estPersistentBytes, vUser.levels[0],
				L"MakeVramUser levels[0] must equal EstimatedPersistentVramBytes(w, h) (persistent-only, no scratch double-count)");
			Assert::AreEqual(estBytes, vUser.levels[0] + estScratchBytes,
				L"MakeVramUser levels[0] + EstimatedScratchVramBytes(w, h) must equal EstimatedVramBytes(w, h)");
			Assert::IsTrue(vUser.levels[0] > 0u && vUser.levels[0] < estBytes,
				L"MakeVramUser levels[0] must strictly exclude scratch arena bytes");
			Assert::AreEqual(static_cast<uint64_t>(0u), vUser.levels.back(), L"MakeVramUser shed level must be 0");

			// Null GPU yields empty ArenaRequests.
			Assert::IsTrue(TdV2GpuEngine::ArenaRequests(nullptr, w, h).empty(), L"ArenaRequests(nullptr) must be empty");

			// Build full Tier::T1 ScratchArena plan.
			const std::vector<VpSkeleton::ArenaRequest> reqs = TdV2GpuEngine::ArenaRequests(ctx.gpu, w, h);
			Assert::IsFalse(reqs.empty(), L"ArenaRequests(gpu, 64, 64) must be non-empty");
			const VpSkeleton::ArenaPlan planT1 = VpSkeleton::PlanArena(reqs, VpSkeleton::Tier::T1);
			Assert::IsFalse(planT1.Empty(), L"Tier::T1 ArenaPlan must be non-empty");

			VpSkeleton::PlTexBackend texBackend(ctx.gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(texBackend);
			Assert::IsTrue(arena.Reserve(planT1), L"ScratchArena::Reserve(planT1) failed");

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;

			ComplexSceneBundle f1 = BuildComplexFrame(1, 1.5, 0.5, /*stampSpecialRegions=*/false);
			FrameProcessInput in1 = MakeFrameInput(f1, 1, /*withPeaks=*/true, /*transformIdentified8x8=*/false);

			// Run private-texture GPU engine (arena == nullptr) as baseline.
			GpuEngineGuard privGuard(ctx.gpu, cfg);
			StandInRegistry privSi;
			const GpuProcessResult privRes = privGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, nullptr, &privSi);
			Assert::IsTrue(privRes.succeeded && !privRes.scratchShort, L"Private-texture GPU baseline failed");
			Assert::IsTrue(MaxAbsDiffRect(privRes.outputY, f1.receivedY, f1.active) > 2.0,
				L"Negative control: baseline GPU output must differ from receivedY by > 2.0 codes");

			// Run arena-backed GPU engine on full Tier::T1 plan -> succeeds & matches private within 1e-5!
			GpuEngineGuard arenaGuard(ctx.gpu, cfg);
			StandInRegistry arenaSi;
			arena.BeginFrame();
			const GpuProcessResult arenaRes = arenaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, &arena, &arenaSi);
			Assert::IsTrue(arenaRes.succeeded, L"Arena-backed Tier::T1 ProcessFrame failed");
			Assert::IsFalse(arenaRes.scratchShort || arenaGuard.engine.ScratchShort(), L"Full T1 plan must not be scratchShort");
			Assert::IsFalse(arenaSi.IsActive(StandInKind::GpuScratchShortage), L"GpuScratchShortage must not be active on T1");
			Assert::IsFalse(arena.FrameDecision().engaged, L"ScratchArena FrameDecision must not be engaged on T1");
			Assert::IsTrue(arena.Acquired() > 0u, L"ScratchArena must record acquired textures");
			Assert::IsTrue(arenaGuard.engine.HasCarry(), L"Successful arena frame must establish carry");

			Assert::IsTrue(MaxAbsDiffFull(arenaRes.outputY, privRes.outputY) <= 1e-5, L"Arena vs private outputY mismatch > 1e-5");
			Assert::IsTrue(MaxAbsDiffFull(arenaRes.outputClean, privRes.outputClean) <= 1e-5, L"Arena vs private outputClean mismatch > 1e-5");
			Assert::IsTrue(MaxAbsDiffFull(arenaRes.tdDelta, privRes.tdDelta) <= 1e-5, L"Arena vs private tdDelta mismatch > 1e-5");

			// ---- Force arena shortage #1: Shed to Tier::T0 (sheds all T1 TD requests) ----
			const VpSkeleton::ArenaPlan planT0 = VpSkeleton::PlanArena(reqs, VpSkeleton::Tier::T0);
			Assert::IsTrue(arena.Reserve(planT0), L"ScratchArena::Reserve(planT0) failed");

			StandInRegistry shortSi;
			const uint64_t failBefore = arenaGuard.engine.Failures();
			arena.BeginFrame();
			const GpuProcessResult shortRes = arenaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, &arena, &shortSi);

			Assert::IsFalse(shortRes.succeeded, L"Shed-to-T0 arena shortage MUST fail visibly (succeeded == false)");
			Assert::IsTrue(shortRes.scratchShort && arenaGuard.engine.ScratchShort(), L"scratchShort must be true on T0 shed");
			Assert::AreEqual(failBefore + 1u, arenaGuard.engine.Failures(), L"Failures() must increment on scratch shortage");
			Assert::IsFalse(arenaGuard.engine.LastError().empty(), L"LastError() must be non-empty on scratch shortage");
			Assert::IsFalse(shortRes.lastError.empty(), L"res.lastError must be non-empty on scratch shortage");
			Assert::IsTrue(shortSi.IsActive(StandInKind::GpuScratchShortage), L"StandInKind::GpuScratchShortage must be engaged");
			Assert::IsTrue(arena.FrameDecision().engaged, L"ScratchArena::FrameDecision must be engaged on shortage");
			Assert::IsFalse(arenaGuard.engine.HasCarry(), L"Carry must be reset on scratch shortage");
			Assert::IsTrue(shortRes.carryReset, L"carryReset must be true when pre-existing carry was reset by shortage");
			Assert::AreEqual(0, shortRes.dispatchCount, L"Zero GPU dispatches allowed on scratch shortage");
			Assert::AreEqual(0.0, MaxAbsDiffFull(shortRes.outputY, f1.receivedY),
				L"outputY must stay unmodified on scratch shortage (ZERO silent fallback to private textures!)");
			Assert::AreEqual(static_cast<uint64_t>(0u), arena.NestedScopes(),
				L"ArenaScopeGuard must cleanly close scope on T0 shortage (NestedScopes == 0)");

			// ---- M3: Seed & Cut frames (refSpecs.empty()) MUST succeed WITHOUT tripping GpuScratchShortage
			//      even under a tight Tier::T0 arena (0 scratch textures reserved for TD)! ----
			{
				FrameProcessInput seedIn = MakeFrameInput(f1, 10, /*withPeaks=*/false, /*transformIdentified8x8=*/false);
				StandInRegistry seedSi;
				arena.BeginFrame();
				const GpuProcessResult seedRes = arenaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, seedIn, &arena, &seedSi);
				Assert::IsTrue(seedRes.succeeded, L"M3: Seed frame (no refs) must succeed under tight Tier::T0 arena");
				Assert::IsFalse(seedRes.scratchShort, L"M3: Seed frame must NOT trip scratchShort under tight arena");
				Assert::IsFalse(seedSi.IsActive(StandInKind::GpuScratchShortage), L"M3: Seed frame must NOT engage GpuScratchShortage");
				Assert::IsTrue(arenaGuard.engine.HasCarry(), L"M3: Seed frame under tight arena must establish carry");
				Assert::AreEqual(0, seedRes.dispatchCount, L"M3: Seed frame must issue 0 compute dispatches");
				Assert::AreEqual(static_cast<uint64_t>(0u), arena.NestedScopes(), L"M3: Seed frame NestedScopes must be 0");

				FrameProcessInput cutIn = MakeFrameInput(f1, 11, /*withPeaks=*/true, /*transformIdentified8x8=*/false, /*isCut=*/true);
				StandInRegistry cutSi;
				arena.BeginFrame();
				const GpuProcessResult cutRes = arenaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, cutIn, &arena, &cutSi);
				Assert::IsTrue(cutRes.succeeded, L"M3: Cut frame (refSpecs empty) must succeed under tight Tier::T0 arena");
				Assert::IsFalse(cutRes.scratchShort, L"M3: Cut frame must NOT trip scratchShort under tight arena");
				Assert::IsFalse(cutSi.IsActive(StandInKind::GpuScratchShortage), L"M3: Cut frame must NOT engage GpuScratchShortage");
				Assert::IsTrue(cutRes.carryReset && arenaGuard.engine.HasCarry(), L"M3: Cut frame must reset and re-seed carry");
				Assert::AreEqual(static_cast<uint64_t>(0u), arena.NestedScopes(), L"M3: Cut frame NestedScopes must be 0");

				// Negative control: immediately following the successful seed/cut on the EXACT SAME Tier::T0 arena,
				// a frame WITH active peaks MUST fail visibly with GpuScratchShortage!
				StandInRegistry negShortSi;
				arena.BeginFrame();
				const GpuProcessResult negShortRes = arenaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, &arena, &negShortSi);
				Assert::IsFalse(negShortRes.succeeded, L"M3 neg-ctrl: active frame on T0 arena must fail visibly");
				Assert::IsTrue(negShortRes.scratchShort, L"M3 neg-ctrl: active frame on T0 arena must set scratchShort");
				Assert::IsTrue(negShortSi.IsActive(StandInKind::GpuScratchShortage), L"M3 neg-ctrl: must engage GpuScratchShortage");
				Assert::AreEqual(static_cast<uint64_t>(0u), arena.NestedScopes(), L"M3 neg-ctrl: NestedScopes must stay 0");
			}

			// ---- Force arena shortage #2 (1-texture undersized budget): missing just 1 RGBA32F texture ----
			std::vector<VpSkeleton::ArenaRequest> partialReqs = reqs;
			bool reducedOne = false;
			for (auto& r : partialReqs)
			{
				if (r.shape.fmt == VpSkeleton::TexFormat::RGBA32F && r.count > 1)
				{
					--r.count;
					reducedOne = true;
					break;
				}
			}
			Assert::IsTrue(reducedOne, L"Test setup failed to reduce RGBA32F request count by 1");
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(partialReqs, VpSkeleton::Tier::T1)), L"Reserve(partial) failed");
			StandInRegistry partialSi;
			arena.BeginFrame();
			const GpuProcessResult partialRes = arenaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, &arena, &partialSi);
			Assert::IsFalse(partialRes.succeeded, L"1-texture undersized arena must fail visibly");
			Assert::IsTrue(partialRes.scratchShort, L"1-texture undersized arena must set scratchShort == true");
			Assert::IsTrue(partialSi.IsActive(StandInKind::GpuScratchShortage), L"GpuScratchShortage must be active on partial shortage");
			Assert::AreEqual(0.0, MaxAbsDiffFull(partialRes.outputY, f1.receivedY), L"Partial shortage must leave outputY unmodified");
			Assert::AreEqual(static_cast<uint64_t>(0u), arena.NestedScopes(),
				L"ArenaScopeGuard must cleanly close scope on partial shortage (NestedScopes == 0)");

			// ---- Automatic recovery when Tier::T1 is restored ----
			Assert::IsTrue(arena.Reserve(planT1), L"Re-reserve T1 failed");
			StandInRegistry recovSi;
			arena.BeginFrame();
			const GpuProcessResult recovRes = arenaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, &arena, &recovSi);
			Assert::IsTrue(recovRes.succeeded && !recovRes.scratchShort, L"Recovery on restored T1 failed");
			Assert::IsTrue(MaxAbsDiffRect(recovRes.outputY, f1.receivedY, f1.active) > 2.0, L"Recovered T1 frame must resume real repair");
			Assert::AreEqual(static_cast<uint64_t>(0u), arena.NestedScopes(),
				L"ArenaScopeGuard must maintain NestedScopes == 0 through recovery");

			// ---- Absent / Invalid Inputs: null pl_gpu, null pl_dispatch, empty frame, invalid sourceBits (0, 25) ----
			{
				GpuEngineGuard errGuard(ctx.gpu, cfg);
				uint64_t expectedFails = 0;

				// 1. Null pl_gpu
				StandInRegistry si;
				const GpuProcessResult rNullGpu = errGuard.engine.ProcessFrame(nullptr, ctx.dispatch, in1, nullptr, &si);
				Assert::IsFalse(rNullGpu.succeeded, L"Null pl_gpu must fail visibly");
				Assert::IsTrue(si.IsActive(StandInKind::GpuDispatchFailed), L"Null pl_gpu must engage GpuDispatchFailed");
				Assert::IsFalse(errGuard.engine.LastError().empty(), L"Null pl_gpu must set LastError()");
				Assert::AreEqual(++expectedFails, errGuard.engine.Failures(), L"Null pl_gpu must increment Failures()");

				// 2. Null pl_dispatch
				si.Reset();
				const GpuProcessResult rNullDisp = errGuard.engine.ProcessFrame(ctx.gpu, nullptr, in1, nullptr, &si);
				Assert::IsFalse(rNullDisp.succeeded, L"Null pl_dispatch must fail visibly");
				Assert::IsTrue(si.IsActive(StandInKind::GpuDispatchFailed), L"Null pl_dispatch must engage GpuDispatchFailed");
				Assert::IsFalse(errGuard.engine.LastError().empty(), L"Null pl_dispatch must set LastError()");
				Assert::AreEqual(++expectedFails, errGuard.engine.Failures(), L"Null pl_dispatch must increment Failures()");

				// 3. Empty frame
				si.Reset();
				FrameProcessInput emptyIn;
				const GpuProcessResult rEmpty = errGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, emptyIn, nullptr, &si);
				Assert::IsFalse(rEmpty.succeeded, L"Empty frame must fail visibly");
				Assert::IsTrue(si.IsActive(StandInKind::GpuDispatchFailed), L"Empty frame must engage GpuDispatchFailed");
				Assert::IsFalse(errGuard.engine.LastError().empty(), L"Empty frame must set LastError()");
				Assert::AreEqual(++expectedFails, errGuard.engine.Failures(), L"Empty frame must increment Failures()");

				// 4 & 5. Invalid sourceBits (0 and 25)
				for (int badBits : { 0, 25 })
				{
					Config badCfg = cfg;
					badCfg.sourceBits = badBits;
					errGuard.engine.SetConfig(badCfg);
					si.Reset();
					const GpuProcessResult rBits = errGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, nullptr, &si);
					Assert::IsFalse(rBits.succeeded, FormatMsg("Invalid sourceBits=%.0f must fail visibly", static_cast<double>(badBits)).c_str());
					Assert::IsTrue(si.IsActive(StandInKind::NonFiniteClosure), L"Invalid sourceBits must engage NonFiniteClosure");
					Assert::IsFalse(errGuard.engine.LastError().empty(), L"Invalid sourceBits must set LastError()");
					Assert::AreEqual(++expectedFails, errGuard.engine.Failures(), L"Invalid sourceBits must increment Failures()");
					Assert::IsFalse(errGuard.engine.HasCarry(), L"Invalid sourceBits must reset carry");
					Assert::IsTrue(rBits.carryReset, L"Invalid sourceBits must set carryReset == true");
				}
			}
			ctx.AssertCleanLog("ScratchArenaShortageAndAbsentInputsFailVisiblyWithoutSilentFallback");
		}

		// =========================================================================
		// 4. Zero NaN / +Inf / -Inf Propagation on GPU Shaders Across receivedY,
		//    cleanY, prevPeak.cleanPlane, CellMotionField, and retainedGrainVar
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ZeroNanInfPropagationOnGpuShadersAcrossRefMotionAndGrainInputs)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ZeroNanInfPropagationOnGpuShadersAcrossRefMotionAndGrainInputs)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			const double kNaN  = std::numeric_limits<double>::quiet_NaN();
			const double kPInf = std::numeric_limits<double>::infinity();
			const double kNInf = -std::numeric_limits<double>::infinity();

			// ---- NEGATIVE CONTROL (Real D3D11 WARP Shader + CPU FP32):
			//      Prove un-guarded FP32 arithmetic on D3D11 WARP genuinely propagates NaN / +Inf / -Inf
			//      (so IEEE-754 bitmask guard td_is_bad is actively protecting the TD shaders, NOT vacuous!). ----
			{
				const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
				Assert::IsNotNull(fmtR32, L"R32F unsupported on WARP");
				struct NegCtrlTexGuard
				{
					pl_gpu gpu = nullptr;
					pl_tex tex = nullptr;
					explicit NegCtrlTexGuard(pl_gpu g) : gpu(g) {}
					~NegCtrlTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
					NegCtrlTexGuard(const NegCtrlTexGuard&) = delete;
					NegCtrlTexGuard& operator=(const NegCtrlTexGuard&) = delete;
				};
				NegCtrlTexGuard inTex(ctx.gpu);
				NegCtrlTexGuard outTex(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inTex.tex, 4, 1, fmtR32, true, false, true, false), L"NegCtrl inTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outTex.tex, 4, 1, fmtR32, true, true, false, true), L"NegCtrl outTex alloc");

				const float badInputs[4] = {
					static_cast<float>(kNaN),
					static_cast<float>(kPInf),
					static_cast<float>(kNInf),
					42.0f
				};
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, inTex.tex, badInputs), L"NegCtrl upload failed");

				const char* unguardedBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= 4 || p.y >= 1) return;
float v = texelFetch(src_bad, p, 0).x;
float y = v * 0.5 + 10.0;
imageStore(dst_bad, p, vec4(y, 0.0, 0.0, 0.0));
)GLSL";
				pl_shader_desc d[2] = {
					VpvGpu::Sampled("src_bad", inTex.tex),
					VpvGpu::Storage("dst_bad", outTex.tex)
				};
				const bool dispOk = VpvGpu::Pass(ctx.dispatch, "td_v2_negctrl_unguarded_fp32", "", unguardedBody,
				                                 d, 2, nullptr, 0, 1, 1, 0, 4, 1);
				float badOutputs[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				const bool dlOk = dispOk && Detail::DownloadFloats(ctx.gpu, outTex.tex, badOutputs);

				Assert::IsTrue(dlOk, L"NegCtrl un-guarded D3D11 compute pass failed");
				Assert::IsTrue(std::isnan(badOutputs[0]), L"Negative control: D3D11 WARP must propagate NaN when un-guarded");
				Assert::IsTrue(std::isinf(badOutputs[1]) && badOutputs[1] > 0.0f, L"Negative control: D3D11 WARP must propagate +Inf when un-guarded");
				Assert::IsTrue(std::isinf(badOutputs[2]) && badOutputs[2] < 0.0f, L"Negative control: D3D11 WARP must propagate -Inf when un-guarded");
				Assert::IsTrue(std::isfinite(badOutputs[3]), L"Negative control: finite lane sanity check");
			}

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = false;

			// ---- Case A: NaN / +Inf / -Inf in receivedY -> fail-closed passthrough + carryReset + NonFiniteClosure ----
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				b.receivedY.at(10, 10) = kNaN;
				b.receivedY.at(20, 20) = kPInf;
				b.receivedY.at(30, 30) = kNInf;
				FrameProcessInput in = MakeFrameInput(b, 1, true, false);

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				Assert::IsTrue(gpuRes.succeeded, L"receivedY NaN fail-closed must return cleanly");
				Assert::IsTrue(gpuRes.carryReset && cpuRes.carryReset, L"receivedY NaN must reset carry");
				Assert::AreEqual(cpuRes.nonFiniteCells, gpuRes.nonFiniteCells, L"receivedY NaN nonFiniteCells parity");
				Assert::AreEqual(static_cast<size_t>(b.cellsW * b.cellsH), gpuRes.nonFiniteCells, L"receivedY NaN must count all cells");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::NonFiniteClosure) && cpuSi.IsActive(StandInKind::NonFiniteClosure),
					L"receivedY NaN must engage NonFiniteClosure");
				Assert::AreEqual(0.0, MaxAbsPlane(gpuRes.tdDelta, ActiveRect::Full(b.w, b.h)), L"receivedY NaN tdDelta must be 0");
				Assert::AreEqual(0, gpuRes.dispatchCount, L"receivedY NaN fail-closed must issue 0 dispatches");
			}

			// ---- Case B: NaN / +Inf / -Inf in cleanY (hasCleanSplit = true) -> fail-closed passthrough ----
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				b.curClean.at(12, 14) = kNaN;
				b.curClean.at(22, 24) = kPInf;
				b.curClean.at(32, 34) = kNInf;
				FrameProcessInput in = MakeFrameInput(b, 2, true, false);
				// Keep receivedY finite so we specifically test the cleanY guard!
				in.receivedY = RenderScene(b.w, b.h, 1.0, 0.5);

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				Assert::IsTrue(gpuRes.succeeded, L"cleanY NaN fail-closed must return cleanly");
				Assert::IsTrue(gpuRes.carryReset && cpuRes.carryReset, L"cleanY NaN must reset carry");
				Assert::AreEqual(cpuRes.nonFiniteCells, gpuRes.nonFiniteCells, L"cleanY NaN nonFiniteCells parity");
				Assert::AreEqual(static_cast<size_t>(b.cellsW * b.cellsH), gpuRes.nonFiniteCells, L"cleanY NaN must count all cells");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::NonFiniteClosure), L"cleanY NaN must engage NonFiniteClosure");
				Assert::AreEqual(0.0, MaxAbsDiffFull(gpuRes.outputY, in.receivedY), L"cleanY NaN must pass receivedY untouched");
			}

			// ---- Case C: NaN / +Inf / -Inf inside prevPeak.cleanPlane (GPU Pass 1B warp + Pass 2 + Pass 3 + Pass 4) ----
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				b.prevClean.at(10, 12) = kNaN;
				b.prevClean.at(24, 26) = kPInf;
				b.prevClean.at(38, 40) = kNInf;
				FrameProcessInput in = MakeFrameInput(b, 3, true, false);

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				AssertCpuGpuFrameParity(cpuRes, gpuRes, b.curClean, b.receivedY, b.active, "CaseC-RefCleanNaN");
				Assert::IsTrue(gpuRes.nonFiniteCells > 0u, L"prevPeak NaN/Inf must increment nonFiniteCells");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::NonFiniteClosure), L"prevPeak NaN/Inf must engage NonFiniteClosure");
				// Uncontaminated cells still produce real repair (> 1.5 codes).
				Assert::IsTrue(MaxAbsDiffRect(gpuRes.outputY, b.receivedY, ActiveRect{ 48, 4, 64, 24 }) > 1.5,
					L"Uncontaminated region should still be repaired when other pixels in prevPeak are NaN");
			}

			// ---- Case D: NaN / +Inf / -Inf inside CellMotionField (vx, vy, camVx) ----
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				b.prevMf.vx[1u * b.cellsW + 0u] = kNaN;
				b.prevMf.vy[2u * b.cellsW + 1u] = kPInf;
				b.prevMf.camVx[1u * b.cellsW + 2u] = kNInf;
				FrameProcessInput in = MakeFrameInput(b, 4, true, false);

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				AssertCpuGpuFrameParity(cpuRes, gpuRes, b.curClean, b.receivedY, b.active, "CaseD-MotionNaN");
				Assert::IsTrue(gpuRes.nonFiniteCells >= 3u, L"Motion NaN/+Inf/-Inf must report >= 3 nonFiniteCells");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::NonFiniteClosure), L"Motion NaN/Inf must engage NonFiniteClosure");
			}

			// ---- Case E: NaN / +Inf / -Inf / negative inside retainedGrainVar ----
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				b.retainedGrainVar[0] = kNaN;
				b.retainedGrainVar[5] = kPInf;
				b.retainedGrainVar[10] = kNInf;
				b.retainedGrainVar[15] = -4.0;
				FrameProcessInput in = MakeFrameInput(b, 5, true, false);

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				AssertCpuGpuFrameParity(cpuRes, gpuRes, b.curClean, b.receivedY, b.active, "CaseE-GrainVarNaN");
				Assert::AreEqual(static_cast<size_t>(4u), gpuRes.nonFiniteCells,
					L"4 invalid retainedGrainVar cells must produce exact nonFiniteCells == 4");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::NonFiniteClosure), L"retainedGrainVar NaN/Inf must engage NonFiniteClosure");
			}

			// ---- Case F: Combined simultaneous NaN/+Inf/-Inf across prevPeak + CellMotionField + retainedGrainVar ----
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				b.prevClean.at(8, 10) = kNaN;
				b.prevClean.at(28, 30) = kPInf;
				b.prevMf.vx[0u * b.cellsW + 3u] = kNInf;
				b.prevMf.camVx[3u * b.cellsW + 0u] = kNaN;
				b.retainedGrainVar[6] = kPInf;
				b.retainedGrainVar[9] = kNaN;
				FrameProcessInput in = MakeFrameInput(b, 6, true, false);

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				AssertCpuGpuFrameParity(cpuRes, gpuRes, b.curClean, b.receivedY, b.active, "CaseF-CombinedNaN");
				Assert::IsTrue(gpuRes.nonFiniteCells >= 5u, L"Combined NaN/Inf must count all closures");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::NonFiniteClosure), L"Combined NaN/Inf must engage NonFiniteClosure");
			}

			// ---- Case G (M1): Simultaneous NaN/+Inf in BOTH prevPeak AND nextPeak -> exact +2 nonFiniteCells parity! ----
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				b.prevClean.at(10, 12) = kNaN;
				b.nextClean.at(36, 38) = kPInf;
				FrameProcessInput in = MakeFrameInput(b, 7, true, false);

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				AssertCpuGpuFrameParity(cpuRes, gpuRes, b.curClean, b.receivedY, b.active, "CaseG-MultiRefNaN");
				Assert::AreEqual(static_cast<size_t>(2u), cpuRes.nonFiniteCells,
					L"M1 CPU baseline: simultaneous NaN in prevPeak + nextPeak must yield 2 nonFiniteCells");
				Assert::AreEqual(cpuRes.nonFiniteCells, gpuRes.nonFiniteCells,
					L"M1 GPU parity: simultaneous NaN in prevPeak + nextPeak must report +2 (NOT +1)!");
				Assert::IsTrue(gpuSi.IsActive(StandInKind::NonFiniteClosure), L"M1 multi-ref NaN must engage NonFiniteClosure");
			}

			// ---- Case H (H3): NaN deadZonePhi & NaN step/zeroFrac must NOT crash GLSL compile & must match CPU <= 1e-3 ----
			for (bool xform8x8 : { false, true })
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				FrameProcessInput in = MakeFrameInput(b, xform8x8 ? 8 : 9, true, xform8x8);
				in.deadZonePhi = kNaN;

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				Assert::IsTrue(gpuRes.succeeded, L"H3: NaN deadZonePhi must NOT crash GLSL compilation or dispatch");
				AssertCpuGpuFrameParity(cpuRes, gpuRes, b.curClean, b.receivedY, b.active,
					xform8x8 ? "CaseH-NaNPhi-8x8" : "CaseH-NaNPhi-Unknown");
			}
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				FrameProcessInput in = MakeFrameInput(b, 10, true, false);
				in.estimatedStepDelta = kNaN;
				in.zeroCoeffFraction = kNaN;

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				StandInRegistry cpuSi, gpuSi;

				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
				const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

				Assert::IsTrue(gpuRes.succeeded, L"H3: NaN stepDelta/zeroFrac must fail closed cleanly without GLSL error");
				Assert::IsTrue(cpuSi.IsActive(StandInKind::A2StatsInvalid) && gpuSi.IsActive(StandInKind::A2StatsInvalid),
					L"H3: NaN stepDelta/zeroFrac with hasStepPrior=true must engage A2StatsInvalid on CPU & GPU");
				Assert::IsTrue(cpuSi.IsActive(StandInKind::NonFiniteClosure) && gpuSi.IsActive(StandInKind::NonFiniteClosure),
					L"H3: NaN stepDelta/zeroFrac with hasStepPrior=true must engage NonFiniteClosure on CPU & GPU");
				AssertCpuGpuFrameParity(cpuRes, gpuRes, b.curClean, b.receivedY, b.active, "CaseH-NaNStepPrior");
			}

			// ---- Case I (H3): Dynamic UBO per-frame P16 stepDelta & zeroCoeffFraction across consecutive frames ----
			{
				ComplexSceneBundle b = BuildComplexFrame(1, 1.0, 0.5, false);
				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);

				struct StepSpec { double delta; double zf; const char* tag; };
				const StepSpec specs[3] = {
					{ 4.0,  0.05, "CaseI-Step4" },
					{ 28.0, 0.55, "CaseI-Step28" },
					{ 12.0, 0.25, "CaseI-Step12" }
				};

				TdV2Plane gpuOutStep4, gpuOutStep28;
				for (int idx = 0; idx < 3; ++idx)
				{
					FrameProcessInput in = MakeFrameInput(b, 20 + static_cast<uint64_t>(idx), true, false);
					in.estimatedStepDelta = specs[idx].delta;
					in.zeroCoeffFraction = specs[idx].zf;

					const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, nullptr);
					const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
					AssertCpuGpuFrameParity(cpuRes, gpuRes, b.curClean, b.receivedY, b.active, specs[idx].tag);
					if (idx == 0) gpuOutStep4 = gpuRes.outputY;
					if (idx == 1) gpuOutStep28 = gpuRes.outputY;
				}
				// Negative control: changing stepDelta/zeroFrac on the same engine MUST materially alter GPU output!
				const double stepDiff = MaxAbsDiffRect(gpuOutStep4, gpuOutStep28, b.active);
				Assert::IsTrue(stepDiff > 1.0,
					FormatMsg("H3 negative control failed: stepDelta 4 vs 28 GPU diff=%.4f <= 1.0 (UBO stale?)", stepDiff).c_str());
			}

			// ---- Case J (MEDIUM-6): GPU Pass 3B (transformIdentified8x8) non-finite pred_clean / cur_clean closes
			//      entire 8x8 block to delta == 0.0 (NEVER projecting against 0.0!) and increments nonFiniteCells! ----
			{
				struct LocalTex
				{
					pl_gpu gpu = nullptr;
					pl_tex tex = nullptr;
					explicit LocalTex(pl_gpu g) : gpu(g) {}
					~LocalTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				};
				const pl_fmt fmtR16    = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R16);
				const pl_fmt fmtR32    = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
				const pl_fmt fmtRG32   = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
				const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
				Assert::IsNotNull(fmtR16); Assert::IsNotNull(fmtR32); Assert::IsNotNull(fmtRG32); Assert::IsNotNull(fmtRGBA32);

				// (J1) Direct WARP dispatch of Shaders::kPass3bDctPocs with single NaN in pred_clean inside block [0..8)^2
				//      while neighbor block [8..16)^2 is 100% finite (positive control):
				const int pw = 16, ph = 16;
				LocalTex dInTex(ctx.gpu), curTex(ctx.gpu), predTex(ctx.gpu), focusTex(ctx.gpu), flagsTex(ctx.gpu), dOutTex(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, dInTex.tex, pw, ph, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, curTex.tex, pw, ph, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, predTex.tex, pw, ph, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, focusTex.tex, 1, 1, fmtRGBA32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, flagsTex.tex, pw, ph, fmtR16, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, dOutTex.tex, pw, ph, fmtRG32, true, true, false, true));

				std::vector<float> dInBuf(static_cast<size_t>(pw * ph) * 2u, 0.0f);
				std::vector<float> curBuf(static_cast<size_t>(pw * ph), 500.0f);
				std::vector<float> predBuf(static_cast<size_t>(pw * ph), 500.0f);
				std::vector<uint16_t> flagsBuf(static_cast<size_t>(pw * ph), static_cast<uint16_t>(1u));
				for (int i = 0; i < pw * ph; ++i)
					dInBuf[static_cast<size_t>(i) * 2u] = 6.0f; // active non-zero delta inside [-theta, +theta]
				predBuf[3 * pw + 3] = std::numeric_limits<float>::quiet_NaN(); // single NaN in pred_clean block (0,0)!
				const float focusZero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, dInTex.tex, dInBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, curTex.tex, curBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, predTex.tex, predBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, focusTex.tex, focusZero));
				{
					pl_tex_transfer_params tp{};
					tp.tex = flagsTex.tex;
					tp.ptr = flagsBuf.data();
					Assert::IsTrue(pl_tex_upload(ctx.gpu, &tp));
				}

				const std::string p3bHdr = Detail::StaticGeomDefines(pw, ph, 1, 1, 16)
					+ Shaders::BuildDctBasisHeader() + Shaders::kCoreHelpers + Shaders::kPass3bDctHeader;
				pl_shader_desc p3bD[6] = {
					VpvGpu::Sampled("delta_in", dInTex.tex),
					VpvGpu::Sampled("cur_clean", curTex.tex),
					VpvGpu::Sampled("pred_clean", predTex.tex),
					VpvGpu::Sampled("cell_focus", focusTex.tex),
					VpvGpu::Sampled("ref_flags", flagsTex.tex),
					VpvGpu::Storage("delta_out", dOutTex.tex)
				};
				float uBx0 = 0.0f, uBy0 = 0.0f, uBx1 = 16.0f, uBy1 = 16.0f;
				float uIters = 2.0f, uResMode = 0.0f, uStep = 24.0f, uPhi = static_cast<float>(kDeadZonePhiInter), uPeak = 1023.0f;
				float uHasExplicitPb = 1.0f;
				pl_shader_var p3bV[10] = {
					VpvGpu::Var("u_bx0", &uBx0), VpvGpu::Var("u_by0", &uBy0),
					VpvGpu::Var("u_bx1", &uBx1), VpvGpu::Var("u_by1", &uBy1),
					VpvGpu::Var("u_pocs_iters", &uIters), VpvGpu::Var("u_residual_mode", &uResMode),
					VpvGpu::Var("u_step_delta", &uStep), VpvGpu::Var("u_deadzone_phi", &uPhi),
					VpvGpu::Var("u_peak_code", &uPeak), VpvGpu::Var("u_has_explicit_pb", &uHasExplicitPb)
				};
				Assert::IsTrue(VpvGpu::Pass(ctx.dispatch, "td_v2_test_m6_p3b_nan_pred", p3bHdr, Shaders::kPass3bDctPocs,
				                            p3bD, 6, p3bV, 10, 2, 2, (5u * 64u) * sizeof(float), 8, 8),
					L"MEDIUM-6: direct kPass3bDctPocs dispatch failed");
				std::vector<float> dOutBuf(static_cast<size_t>(pw * ph) * 2u, -99.0f);
				Assert::IsTrue(Detail::DownloadFloats(ctx.gpu, dOutTex.tex, dOutBuf.data()));
				// Block [0..8)x[0..8) with NaN pred_clean MUST close ALL 64 pixels to exact delta==0.0, flag==2.0!
				for (int y = 0; y < 8; ++y)
				{
					for (int x = 0; x < 8; ++x)
					{
						const size_t idx = (static_cast<size_t>(y) * pw + x) * 2u;
						Assert::AreEqual(0.0f, dOutBuf[idx], L"MEDIUM-6: NaN pred_clean block must close delta to exact 0.0");
						Assert::AreEqual(2.0f, dOutBuf[idx + 1u], L"MEDIUM-6: NaN pred_clean block must set nonFinite flag 2.0");
					}
				}
				// Positive control: neighbor valid block [8..16)x[0..8) keeps active non-zero delta (> 1.0)!
				Assert::IsTrue(std::fabs(dOutBuf[(0u * pw + 8u) * 2u]) > 1.0f,
					L"MEDIUM-6 positive control: valid neighbor 8x8 block must retain non-zero delta");
				Assert::AreEqual(0.0f, dOutBuf[(0u * pw + 8u) * 2u + 1u],
					L"MEDIUM-6 positive control: valid neighbor 8x8 block must not set nonFinite flag");

				// (J2) End-to-end ProcessFrameGpu with transformIdentified8x8=true + single NaN in curCleanTex
				//      inside block [24..32)x[24..32): entire 8x8 block closes to delta==0.0 & increments nonFiniteCells!
				const int ew = 64, eh = 64;
				const ActiveRect eFull = ActiveRect::Full(ew, eh);
				const CellMotionField eStill = CellMotionField::Uniform(4, 4, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				const TdV2Plane eMaster = RenderScene(ew, eh, 0.0, 0.0);
				const TdV2Plane eNoisy  = AddCodingDamage(eMaster, 8.0, 4410u, 0.0, eFull);
				TdV2Plane eCleanNan = eNoisy;
				eCleanNan.at(26, 26) = kNaN;

				LocalTex eRec(ctx.gpu), eClean(ctx.gpu), eRef(ctx.gpu), eOutY(ctx.gpu), eOutClean(ctx.gpu), eOutDelta(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, eRec.tex, ew, eh, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, eClean.tex, ew, eh, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, eRef.tex, ew, eh, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, eOutY.tex, ew, eh, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, eOutClean.tex, ew, eh, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, eOutDelta.tex, ew, eh, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, eRec.tex, eNoisy));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, eClean.tex, eCleanNan));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, eRef.tex, eMaster));

				for (ResidualMode rm : { ResidualMode::Cell, ResidualMode::Strict })
				{
					Config c8 = cfg;
					c8.residualMode = rm;
					GpuEngineGuard g8(ctx.gpu, c8);
					GpuFrameInput z8In;
					z8In.seq = (rm == ResidualMode::Strict) ? 4412 : 4411;
					z8In.w = ew; z8In.h = eh;
					z8In.receivedYTex = eRec.tex;
					z8In.cleanYTex = eClean.tex;
					z8In.hasCleanSplit = true;
					z8In.activeRect = eFull;
					z8In.prevPeak = { eRef.tex, &eStill, false };
					z8In.nextPeak = { eRef.tex, &eStill, false };
					z8In.hasStepPrior = true;
					z8In.estimatedStepDelta = 24.0;
					z8In.deadZonePhi = kDeadZonePhiInter;
					z8In.zeroCoeffFraction = 0.35;
					z8In.transformIdentified8x8 = true;
					z8In.codecModelPbTex = eRef.tex; // Explicit Field-B P_B required under Owner H-1 / TD-U3 for 8x8 DCT POCS!

					GpuFrameOutput z8Out;
					z8Out.outputYTex = eOutY.tex;
					z8Out.outputCleanTex = eOutClean.tex;
					z8Out.tdDeltaTex = eOutDelta.tex;
					z8Out.readbackCellDiagnostics = true;
					StandInRegistry z8Si;
					Assert::IsTrue(g8.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, z8In, z8Out, nullptr, &z8Si),
						L"MEDIUM-6: ProcessFrameGpu 8x8 with NaN curClean failed");
					Assert::IsTrue(z8Out.nonFiniteCells >= 1u, L"MEDIUM-6: 8x8 NaN block must increment nonFiniteCells >= 1");
					Assert::IsTrue(z8Si.IsActive(StandInKind::NonFiniteClosure),
						L"MEDIUM-6: 8x8 NaN block must engage NonFiniteClosure");
					TdV2Plane dlY, dlDelta;
					bool bnd = false;
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, eOutY.tex, ew, eh, dlY));
					Assert::IsTrue(Detail::DownloadDeltaRG32F(ctx.gpu, eOutDelta.tex, ew, eh, dlDelta, bnd));
					AssertAllFinitePlane(dlY, L"MEDIUM-6: 8x8 NaN block outputY must be 100% finite");
					AssertAllFinitePlane(dlDelta, L"MEDIUM-6: 8x8 NaN block tdDelta must be 100% finite");
					Assert::AreEqual(0.0, MaxAbsPlane(dlDelta, ActiveRect{ 24, 24, 32, 32 }),
						L"MEDIUM-6: entire 8x8 block containing NaN must close to exact delta == 0.0");
				}
			}
			ctx.AssertCleanLog("ZeroNanInfPropagationOnGpuShadersAcrossRefMotionAndGrainInputs");
		}

		// =========================================================================
		// 5. Mode::Off & Mode::Shadow Byte-Identical Passthrough and Zero GPU
		//    Dispatches in Mode::Off
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(OffAndShadowModesByteIdenticalAndOffIssuesZeroGpuDispatches)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OffAndShadowModesByteIdenticalAndOffIssuesZeroGpuDispatches)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			ComplexSceneBundle b = BuildComplexFrame(1, 1.5, 0.5, /*stampSpecialRegions=*/true);
			FrameProcessInput in = MakeFrameInput(b, 1, /*withPeaks=*/true, /*transformIdentified8x8=*/false);

			// ---- NEGATIVE CONTROL: Mode::On actually modifies pixels (> 2.0 codes) on the exact same input ----
			Config cfgOn = MakePreset(Preset::Reference, Mode::On);
			cfgOn.enableLongAnchor = false;
			cfgOn.enableCarryForward = true;
			cfgOn.pixelBoundKappa = 3.0;
			cfgOn.enableA2eEmpiricalPrior = false;
			cfgOn.enableEmpiricalBayesShrinkage = false;
			GpuEngineGuard onGuard(ctx.gpu, cfgOn);
			const GpuProcessResult onRes = onGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
			Assert::IsTrue(onRes.succeeded, L"Mode::On negative control failed");
			Assert::IsTrue(onRes.dispatchCount > 0, L"Mode::On must issue > 0 GPU dispatches");
			const double onPixelChange = MaxAbsDiffRect(onRes.outputY, b.receivedY, b.active);
			const double onDeltaPeak = MaxAbsPlane(onRes.tdDelta, b.active);
			Assert::IsTrue(onPixelChange > 2.0 && onDeltaPeak > 2.0,
				FormatMsg("Negative control failed: Mode::On change=%.4f, delta=%.4f <= 2.0", onPixelChange, onDeltaPeak).c_str());

			// ---- Mode::Off (with valid GPU/dispatch AND with null GPU/dispatch) ----
			{
				Config cfgOff = cfgOn;
				cfgOff.mode = Mode::Off;
				GpuEngineGuard offGuard(ctx.gpu, cfgOff);

				const GpuProcessResult offRes = offGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
				Assert::IsTrue(offRes.succeeded, L"Mode::Off must succeed");
				Assert::AreEqual(0, offRes.dispatchCount, L"Mode::Off must issue ZERO GPU dispatches");
				Assert::AreEqual(0, offGuard.engine.LastDispatchCount(), L"Mode::Off LastDispatchCount() must be 0");
				Assert::AreEqual(b.receivedY.v.size(), offRes.outputY.v.size(), L"Mode::Off outputY size mismatch");
				Assert::AreEqual(0, std::memcmp(offRes.outputY.v.data(), b.receivedY.v.data(), b.receivedY.v.size() * sizeof(double)),
					L"Mode::Off outputY must be BIT-EXACT identical to receivedY");
				Assert::AreEqual(0.0, MaxAbsPlane(offRes.tdDelta, ActiveRect::Full(b.w, b.h)), L"Mode::Off tdDelta must be 0");

				// Even with null GPU & null dispatch, Mode::Off must succeed cleanly with 0 dispatches!
				const GpuProcessResult offNullRes = offGuard.engine.ProcessFrame(nullptr, nullptr, in, nullptr, nullptr);
				Assert::IsTrue(offNullRes.succeeded, L"Mode::Off with null GPU/dispatch must succeed");
				Assert::AreEqual(0, offNullRes.dispatchCount, L"Mode::Off null GPU dispatchCount must be 0");
				Assert::AreEqual(0, std::memcmp(offNullRes.outputY.v.data(), b.receivedY.v.data(), b.receivedY.v.size() * sizeof(double)),
					L"Mode::Off null GPU outputY must be bit-exact identical to receivedY");
			}

			// ---- Mode::Shadow ----
			{
				Config cfgShadow = cfgOn;
				cfgShadow.mode = Mode::Shadow;
				GpuEngineGuard shGuard(ctx.gpu, cfgShadow);

				const GpuProcessResult shRes = shGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
				Assert::IsTrue(shRes.succeeded, L"Mode::Shadow must succeed");
				Assert::IsTrue(shRes.dispatchCount > 0, L"Mode::Shadow must run full GPU compute passes (dispatchCount > 0)");
				Assert::AreEqual(shRes.dispatchCount, shGuard.engine.LastDispatchCount(), L"Shadow LastDispatchCount mismatch");
				Assert::AreEqual(b.receivedY.v.size(), shRes.outputY.v.size(), L"Shadow outputY size mismatch");
				Assert::AreEqual(0, std::memcmp(shRes.outputY.v.data(), b.receivedY.v.data(), b.receivedY.v.size() * sizeof(double)),
					L"Mode::Shadow outputY MUST be bit-exact identical to receivedY");

				// Shadow diagnostics (tdDelta, outputClean, tdMaps) must match Mode::On within 1e-3!
				const double dDelta = MaxAbsDiffFull(shRes.tdDelta, onRes.tdDelta);
				const double dClean = MaxAbsDiffFull(shRes.outputClean, onRes.outputClean);
				const double dMaps = MaxTdMapsDiff(shRes.tdMaps, onRes.tdMaps);
				Assert::IsTrue(dDelta <= kGpuCpuParityTol, FormatMsg("Shadow vs On tdDelta diff=%.6f", dDelta).c_str());
				Assert::IsTrue(dClean <= kGpuCpuParityTol, FormatMsg("Shadow vs On outputClean diff=%.6f", dClean).c_str());
				Assert::IsTrue(dMaps <= kGpuCpuParityTol, FormatMsg("Shadow vs On tdMaps diff=%.6f", dMaps).c_str());
				Assert::IsTrue(MaxAbsPlane(shRes.tdDelta, b.active) > 2.0, L"Shadow tdDelta must be non-vacuously active");
			}

			// ---- MEDIUM-2: GPU Carry Lifecycle Parity With CPU (Mode::On->Off->On & Non-Consecutive seq Jump!) ----
			{
				ComplexSceneBundle c0 = BuildComplexFrame(0, 1.5, 0.5, false);
				ComplexSceneBundle c1 = BuildComplexFrame(1, 1.5, 0.5, false);
				FrameProcessInput seedIn = MakeFrameInput(c0, 10, /*withPeaks=*/false, false);
				FrameProcessInput nextConsec = MakeFrameInput(c1, 11, /*withPeaks=*/true, false);
				FrameProcessInput nextJump   = MakeFrameInput(c1, 15, /*withPeaks=*/true, false);

				Config cfgOff = cfgOn;
				cfgOff.mode = Mode::Off;

				// (1) Positive control: consecutive seq 10 -> 11 uses carry on BOTH CPU and GPU!
				{
					TdV2ReferenceEngine cpuConsec(cfgOn);
					GpuEngineGuard gpuConsec(ctx.gpu, cfgOn);
					cpuConsec.ProcessFrame(seedIn, nullptr);
					const GpuProcessResult gSeed = gpuConsec.engine.ProcessFrame(ctx.gpu, ctx.dispatch, seedIn, nullptr, nullptr);
					Assert::IsTrue(gSeed.succeeded && gpuConsec.engine.HasCarry());
					const FrameProcessResult cR = cpuConsec.ProcessFrame(nextConsec, nullptr);
					const GpuProcessResult gR = gpuConsec.engine.ProcessFrame(ctx.gpu, ctx.dispatch, nextConsec, nullptr, nullptr);
					Assert::IsTrue(cR.carryUsed && !cR.carryReset, L"MEDIUM-2 positive control: CPU seq 10->11 must use carry");
					Assert::IsTrue(gR.succeeded && gR.carryUsed && !gR.carryReset,
						L"MEDIUM-2 positive control: GPU seq 10->11 must use carry without reset");
				}

				// (2) Mode::On -> Mode::Off -> Mode::On resets carry on BOTH CPU and GPU (no stale pre-Off carry)!
				{
					TdV2ReferenceEngine cpuToggle(cfgOn);
					GpuEngineGuard gpuToggle(ctx.gpu, cfgOn);
					cpuToggle.ProcessFrame(seedIn, nullptr);
					const GpuProcessResult gSeed = gpuToggle.engine.ProcessFrame(ctx.gpu, ctx.dispatch, seedIn, nullptr, nullptr);
					Assert::IsTrue(gSeed.succeeded && gpuToggle.engine.HasCarry());

					cpuToggle.SetConfig(cfgOff);
					gpuToggle.engine.SetConfig(cfgOff);
					Assert::IsFalse(cpuToggle.HasCarry(), L"MEDIUM-2: CPU SetConfig(Off) must reset carry");
					Assert::IsFalse(gpuToggle.engine.HasCarry(), L"MEDIUM-2: GPU SetConfig(Off) must reset carry");
					const GpuProcessResult gOff = gpuToggle.engine.ProcessFrame(ctx.gpu, ctx.dispatch, nextConsec, nullptr, nullptr);
					Assert::IsTrue(gOff.succeeded && gOff.dispatchCount == 0);

					cpuToggle.SetConfig(cfgOn);
					gpuToggle.engine.SetConfig(cfgOn);
					const FrameProcessResult cAfterOff = cpuToggle.ProcessFrame(nextConsec, nullptr);
					const GpuProcessResult gAfterOff = gpuToggle.engine.ProcessFrame(ctx.gpu, ctx.dispatch, nextConsec, nullptr, nullptr);
					Assert::IsFalse(cAfterOff.carryUsed, L"MEDIUM-2: CPU must NOT use stale pre-Off carry");
					Assert::IsTrue(gAfterOff.succeeded && !gAfterOff.carryUsed,
						L"MEDIUM-2: GPU must NOT use stale pre-Off carry after On->Off->On");
					AssertCpuGpuFrameParity(cAfterOff, gAfterOff, c1.curClean, c1.receivedY, c1.active, "M2-OnOffOn");
				}

				// (3) Non-consecutive seq jump (seq 10 -> 15) resets carry on BOTH CPU and GPU (ProcessFrame & ProcessFrameGpu)!
				{
					TdV2ReferenceEngine cpuJump(cfgOn);
					GpuEngineGuard gpuJump(ctx.gpu, cfgOn);
					cpuJump.ProcessFrame(seedIn, nullptr);
					const GpuProcessResult gSeed = gpuJump.engine.ProcessFrame(ctx.gpu, ctx.dispatch, seedIn, nullptr, nullptr);
					Assert::IsTrue(gSeed.succeeded && gpuJump.engine.HasCarry());

					const FrameProcessResult cJ = cpuJump.ProcessFrame(nextJump, nullptr);
					const GpuProcessResult gJ = gpuJump.engine.ProcessFrame(ctx.gpu, ctx.dispatch, nextJump, nullptr, nullptr);
					Assert::IsTrue(cJ.carryReset && !cJ.carryUsed, L"MEDIUM-2: CPU seq jump 10->15 must reset carry");
					Assert::IsTrue(gJ.succeeded && gJ.carryReset && !gJ.carryUsed,
						L"MEDIUM-2: GPU ProcessFrame seq jump 10->15 must reset carry");
					AssertCpuGpuFrameParity(cJ, gJ, c1.curClean, c1.receivedY, c1.active, "M2-SeqJump");

					// Zero-copy ProcessFrameGpu seq jump (10 -> 15) parity:
					struct LocalTex
					{
						pl_gpu gpu = nullptr;
						pl_tex tex = nullptr;
						explicit LocalTex(pl_gpu g) : gpu(g) {}
						~LocalTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
					};
					const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
					LocalTex r0(ctx.gpu), r1(ctx.gpu), p1(ctx.gpu), n1(ctx.gpu), outY(ctx.gpu);
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, r0.tex, c0.w, c0.h, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, r1.tex, c1.w, c1.h, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, p1.tex, c1.w, c1.h, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, n1.tex, c1.w, c1.h, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outY.tex, c1.w, c1.h, fmtR32, true, true, false, true));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, r0.tex, c0.curClean));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, r1.tex, c1.curClean));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, p1.tex, c1.prevClean));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, n1.tex, c1.nextClean));

					GpuEngineGuard zcJump(ctx.gpu, cfgOn);
					GpuFrameInput zi0;
					zi0.seq = 10; zi0.w = c0.w; zi0.h = c0.h;
					zi0.receivedYTex = r0.tex; zi0.cleanYTex = r0.tex; zi0.hasCleanSplit = true; zi0.activeRect = c0.active;
					GpuFrameOutput zo0; zo0.outputYTex = outY.tex;
					Assert::IsTrue(zcJump.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zi0, zo0, nullptr, nullptr));
					Assert::IsTrue(zcJump.engine.HasCarry());

					GpuFrameInput ziJump;
					ziJump.seq = 15; ziJump.w = c1.w; ziJump.h = c1.h;
					ziJump.receivedYTex = r1.tex; ziJump.cleanYTex = r1.tex; ziJump.hasCleanSplit = true; ziJump.activeRect = c1.active;
					ziJump.prevPeak = { p1.tex, &c1.prevMf, false };
					ziJump.nextPeak = { n1.tex, &c1.nextMf, false };
					ziJump.carryMotion = c1.carryMf; ziJump.hasCarryMotion = true;
					ziJump.hasStepPrior = true; ziJump.estimatedStepDelta = 24.0;
					GpuFrameOutput zoJump; zoJump.outputYTex = outY.tex;
					Assert::IsTrue(zcJump.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, ziJump, zoJump, nullptr, nullptr));
					Assert::IsTrue(zoJump.succeeded && zoJump.carryReset && !zoJump.carryUsed,
						L"MEDIUM-2: ProcessFrameGpu seq jump 10->15 must reset carry visibly");
				}
			}
			ctx.AssertCleanLog("OffAndShadowModesByteIdenticalAndOffIssuesZeroGpuDispatches");
		}

		// =========================================================================
		// 7. TD-S5-OPT: Preset::RealTime Compact Band Path Cuts >55% VRAM, Preserves
		//    12-bit BTB/WTW Without FP16 Clipping, Preserves Two-Seed Grain, and
		//    Maintains Physics Rack-Focus Veto
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(RealTimeCompactBandPathPreservesBtbWtwGrainFocusAndCutsVram)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealTimeCompactBandPathPreservesBtbWtwGrainFocusAndCutsVram)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			// ---- Part A: 4K VRAM Budget Reduction & MakeVramUser Contract ----
			// Per-pixel FP32 footprint derivation (plan L60 — strictly FP32, never FP16):
			//   Reference: 5*RGBA32F(80) + carry(4) + warped(4) + 2*R16(4) + delta(8) + CPU staging(28) = 128 B/px.
			//   RealTime:  4*RG32F(32) + 5/4*RG32F(10) + carry(4) + warped(4) + 2*R16(4) + delta(8) = 62 B/px.
			//   Exact pixel ratio = 62 / 128 = 0.4844 (+ ~0.008 cell-grid overhead = 0.492 < 0.52).
			const uint64_t refVram4k = TdV2GpuEngine::EstimatedVramBytes(3840, 2160, 16, Preset::Reference);
			const uint64_t rtVram4k  = TdV2GpuEngine::EstimatedVramBytes(3840, 2160, 16, Preset::RealTime);
			Assert::IsTrue(refVram4k > 0u && rtVram4k > 0u, L"4K VRAM estimates must be > 0");
			Assert::IsTrue(static_cast<double>(rtVram4k) < 0.52 * static_cast<double>(refVram4k),
				FormatMsg("Preset::RealTime 4K FP32 VRAM (%.0f B) must be < 0.52x Reference (%.0f B)",
					static_cast<double>(rtVram4k), static_cast<double>(refVram4k)).c_str());

			const VpSkeleton::VramUser rtUser = TdV2GpuEngine::MakeVramUser(3840, 2160, 16, Preset::RealTime);
			Assert::AreEqual(static_cast<int>(VpSkeleton::kUserTemporalDetail), static_cast<int>(rtUser.id),
				L"MakeVramUser(RealTime) id must be kUserTemporalDetail");
			Assert::AreEqual(static_cast<int>(VpSkeleton::Tier::T1), static_cast<int>(rtUser.tier),
				L"MakeVramUser(RealTime) tier must be Tier::T1");
			const uint64_t rtPersistent4k = TdV2GpuEngine::EstimatedPersistentVramBytes(3840, 2160, 16, Preset::RealTime);
			const uint64_t rtScratch4k    = TdV2GpuEngine::EstimatedScratchVramBytes(3840, 2160, 16, Preset::RealTime);
			Assert::IsTrue(rtUser.levels.size() >= 2u, L"MakeVramUser(RealTime) must have full + shed-to-0 levels");
			Assert::AreEqual(rtPersistent4k, rtUser.levels[0],
				L"MakeVramUser(RealTime) levels[0] must equal EstimatedPersistentVramBytes(..., Preset::RealTime) (no scratch double-count)");
			Assert::AreEqual(rtVram4k, rtUser.levels[0] + rtScratch4k,
				L"MakeVramUser(RealTime) levels[0] + EstimatedScratchVramBytes(..., Preset::RealTime) must equal EstimatedVramBytes");
			Assert::IsTrue(rtUser.levels[0] > 0u && rtUser.levels[0] < rtVram4k,
				L"MakeVramUser(RealTime) levels[0] must strictly exclude scratch arena bytes");
			Assert::AreEqual(static_cast<uint64_t>(0u), rtUser.levels.back(),
				L"MakeVramUser(RealTime) shed level must be 0");

			const int w = 64;
			const int h = 64;
			const int cw = w / 16;
			const int ch = h / 16;

			// Reserve a ScratchArena strictly sized for Preset::RealTime (full-res FP32 RG32F (M,H) + half-res FP32 RG32F (L,D3)).
			const std::vector<VpSkeleton::ArenaRequest> rtReqs = TdV2GpuEngine::ArenaRequests(ctx.gpu, w, h, 16, Preset::RealTime);
			Assert::IsFalse(rtReqs.empty(), L"ArenaRequests(..., Preset::RealTime) must be non-empty");
			const VpSkeleton::ArenaPlan rtPlan = VpSkeleton::PlanArena(rtReqs, VpSkeleton::Tier::T1);
			Assert::IsFalse(rtPlan.Empty(), L"Preset::RealTime Tier::T1 ArenaPlan must be non-empty");

			VpSkeleton::PlTexBackend texBackend(ctx.gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> rtArena(texBackend);
			Assert::IsTrue(rtArena.Reserve(rtPlan), L"ScratchArena::Reserve(RealTime T1) failed");

			// NEGATIVE CONTROL (Compact Arena vs Reference):
			// Preset::Reference MUST fail visibly (scratchShort == true) on a Preset::RealTime-sized arena,
			// proving Preset::RealTime genuinely operates on compact textures rather than full RGBA32F bands!
			{
				ComplexSceneBundle negB = BuildComplexFrame(1, 1.5, 0.5, false);
				FrameProcessInput negIn = MakeFrameInput(negB, 700, true, false);
				Config cfgRef = MakePreset(Preset::Reference, Mode::On);
				cfgRef.enableLongAnchor = false;
				GpuEngineGuard refGuard(ctx.gpu, cfgRef);
				StandInRegistry refSi;
				rtArena.BeginFrame();
				const GpuProcessResult refOnRtArena = refGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, negIn, &rtArena, &refSi);
				Assert::IsFalse(refOnRtArena.succeeded,
					L"Negative control: Preset::Reference must fail visibly on a Preset::RealTime-sized arena");
				Assert::IsTrue(refOnRtArena.scratchShort,
					L"Negative control: Preset::Reference on RealTime-sized arena must set scratchShort == true");
				Assert::IsTrue(refSi.IsActive(StandInKind::GpuScratchShortage),
					L"Negative control: Preset::Reference on RealTime-sized arena must engage GpuScratchShortage");
				Assert::AreEqual(static_cast<uint64_t>(0u), rtArena.NestedScopes(),
					L"Negative control: ArenaScopeGuard must close cleanly on RealTime-arena shortage");
			}

			// ---- Part B1 (H7a): Genuine Preset::RealTime GPU vs CPU Parity on Moving Content with Distinct Refs ----
			// Distinct moving frames (cur != prev != next, camera pan (1.5, 0.5) px/frame) with letterbox bars:
			// verifies FP32 moments + honest SC-05 half-res L/D3 band split stay within physics-derived tolerance
			// and Plan s3.3 shortcut ledger (<= 10% gain loss vs CPU), with a forced-degraded broken-motion control!
			{
				const double camDx = 1.5;
				const double camDy = 0.5;
				const ActiveRect active{ 0, 4, w, h - 4 };

				const TdV2Plane masterCur  = RenderScene(w, h, 1.0 * camDx, 1.0 * camDy);
				const TdV2Plane masterPrev = RenderScene(w, h, 0.0 * camDx, 0.0 * camDy);
				const TdV2Plane masterNext = RenderScene(w, h, 2.0 * camDx, 2.0 * camDy);

				const double noiseSigma = 8.0;
				TdV2Plane curClean  = AddCodingDamage(masterCur,  noiseSigma, 7051u, 0.25, active);
				TdV2Plane prevClean = AddCodingDamage(masterPrev, 1.5,        7052u, 0.0,  active);
				TdV2Plane nextClean = AddCodingDamage(masterNext, 1.5,        7053u, 0.0,  active);
				FillLetterboxBars(curClean,  active, 64.0,  72.0);
				FillLetterboxBars(prevClean, active, 130.0, 145.0);
				FillLetterboxBars(nextClean, active, 135.0, 150.0);

				const CellMotionField prevMf = CellMotionField::Uniform(cw, ch, -camDx, -camDy, -camDx, -camDy, RegionMotionClass::Camera);
				const CellMotionField nextMf = CellMotionField::Uniform(cw, ch, +camDx, +camDy, +camDx, +camDy, RegionMotionClass::Camera);

				FrameProcessInput rtIn;
				rtIn.seq = 705;
				rtIn.receivedY = curClean;
				rtIn.hasCleanSplit = true;
				rtIn.cleanY = curClean;
				rtIn.activeRect = active;
				rtIn.prevPeak = { &prevClean, &prevMf, false };
				rtIn.nextPeak = { &nextClean, &nextMf, false };
				rtIn.hasStepPrior = true;
				rtIn.estimatedStepDelta = 24.0;
				rtIn.deadZonePhi = kDeadZonePhiInter;
				rtIn.zeroCoeffFraction = 0.35;

				Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
				cfgRt.enableLongAnchor = false;
				cfgRt.enableCarryForward = false;

				TdV2ReferenceEngine cpuRtEng(cfgRt);
				const FrameProcessResult cpuRt = cpuRtEng.ProcessFrame(rtIn, nullptr);

				GpuEngineGuard gpuRtGuard(ctx.gpu, cfgRt);
				rtArena.BeginFrame();
				const GpuProcessResult gpuRt = gpuRtGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, rtIn, &rtArena, nullptr);
				Assert::IsTrue(gpuRt.succeeded && !gpuRt.scratchShort, L"H7a: RealTime moving GPU ProcessFrame failed");
				AssertAllFinitePlane(gpuRt.outputY, L"H7a: RealTime moving outputY must be finite");

				// PROD-9.3: Both CPU and GPU Preset::RealTime run the shared production SC-05 HalfResLowBandSplit twin,
				// so GPU vs CPU parity holds strictly <= kGpuCpuParityTol (1e-3), while SC-05 itself differs non-trivially from full-res L!
				const TdV2Plane curErrPlane = SubtractPlanes(curClean, masterCur);
				const ThreeBandPlanes curErrFull = DecomposeActiveBands(curErrPlane, active);
				TdV2Plane curErrSc05L, curErrSc05D3;
				HalfResLowBandSplit(curErrPlane, active, curErrSc05L, curErrSc05D3);
				const double sc05DiffRmse = std::sqrt(PlaneMse(curErrSc05L, curErrFull.L, active));
				Assert::IsTrue(sc05DiffRmse > 1e-3, L"H7a: SC-05 L-band transfer error must be non-trivial");

				const double baseRmse  = std::sqrt(PlaneMse(curClean, masterCur, active));
				const double cpuRtRmse = std::sqrt(PlaneMse(cpuRt.outputY, masterCur, active));
				const double gpuRtRmse = std::sqrt(PlaneMse(gpuRt.outputY, masterCur, active));
				const double rtVsCpuRmse = std::sqrt(PlaneMse(gpuRt.outputY, cpuRt.outputY, active));
				const double cpuGain = baseRmse - cpuRtRmse;
				const double gpuGain = baseRmse - gpuRtRmse;
				const double sc05RmseTol = 2.0 * sc05DiffRmse + kGpuCpuParityTol;

				Assert::IsTrue(cpuGain > 1.5,
					FormatMsg("H7a non-vacuity: CPU RealTime gain=%.3f <= 1.5 codes", cpuGain).c_str());
				Assert::IsTrue(rtVsCpuRmse <= kGpuCpuParityTol,
					FormatMsg("H7a: RealTime GPU vs CPU RMSE=%.6f > 1e-3 (PROD-9.3 SC-05 parity)", rtVsCpuRmse).c_str());
				Assert::IsTrue(gpuGain >= 0.90 * cpuGain,
					FormatMsg("H7a shortcut ledger: GPU RT gain=%.3f < 0.90 * CPU RT gain (%.3f)", gpuGain, cpuGain).c_str());
				Assert::AreEqual(0.0, MaxAbsDiffRect(gpuRt.outputY, curClean, ActiveRect{ 0, 0, w, active.y0 }),
					L"H7a: RealTime top letterbox bar corrupted");
				Assert::AreEqual(0.0, MaxAbsDiffRect(gpuRt.outputY, curClean, ActiveRect{ 0, active.y1, w, h }),
					L"H7a: RealTime bottom letterbox bar corrupted");

				// FORCED-DEGRADED NEGATIVE CONTROL (Rule 3): Broken/uncompensated motion (vx=vy=0) on the EXACT SAME
				// moving frames diverges far beyond the SC-05 parity bound and loses substantial fidelity!
				const CellMotionField brokenMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				FrameProcessInput brokenIn = rtIn;
				brokenIn.seq = 706;
				brokenIn.prevPeak = { &prevClean, &brokenMf, false };
				brokenIn.nextPeak = { &nextClean, &brokenMf, false };
				rtArena.BeginFrame();
				const GpuProcessResult gpuBroken = gpuRtGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, brokenIn, &rtArena, nullptr);
				Assert::IsTrue(gpuBroken.succeeded, L"H7a negative control dispatch failed");
				const double brokenVsCpuRmse = std::sqrt(PlaneMse(gpuBroken.outputY, cpuRt.outputY, active));
				const double brokenOutRmse   = std::sqrt(PlaneMse(gpuBroken.outputY, masterCur, active));
				Assert::IsTrue(brokenVsCpuRmse > 2.0 * sc05RmseTol,
					FormatMsg("H7a negative control: broken-motion vs CPU RMSE=%.3f <= %.3f", brokenVsCpuRmse, 2.0 * sc05RmseTol).c_str());
				Assert::IsTrue(brokenOutRmse > gpuRtRmse + 1.0,
					FormatMsg("H7a negative control: broken-motion RMSE=%.3f did not degrade vs aligned=%.3f", brokenOutRmse, gpuRtRmse).c_str());
			}

			// ---- Part B2 (H7b): Non-Vacuous Moving 12-bit BTB/WTW ([4..4090]) + 18-bit FP32 Overflow Proof ----
			{
				const ActiveRect full = ActiveRect::Full(w, h);
				const double camDx = 1.5;
				const double camDy = 0.5;
				const CellMotionField prevMf = CellMotionField::Uniform(cw, ch, -camDx, -camDy, -camDx, -camDy, RegionMotionClass::Camera);
				const CellMotionField nextMf = CellMotionField::Uniform(cw, ch, +camDx, +camDy, +camDx, +camDy, RegionMotionClass::Camera);

				// Build distinct rigidly-moving 12-bit frames (cur != prev != next) spanning BTB [4..250], midtones, and WTW [3800..4090]
				// with smooth Hermite band transitions in gy (eliminating stationary-step seam artifacts under subpixel pan)
				// and large M/H contrast (~700-900 codes) so naive FP16 quantization incurs >= 0.25-0.5 code error!
				auto smoothstep = [](double e0, double e1, double t) -> double
				{
					const double u = (std::max)(0.0, (std::min)(1.0, (t - e0) / (e1 - e0)));
					return u * u * (3.0 - 2.0 * u);
				};
				auto render12BitScene = [&](double sx, double sy) -> TdV2Plane
				{
					TdV2Plane p(w, h, 0.0);
					for (int y = 0; y < h; ++y)
					{
						for (int x = 0; x < w; ++x)
						{
							const double gx = static_cast<double>(x) - sx;
							const double gy = static_cast<double>(y) - sy;
							const double vBtb = 128.0 + 58.0 * std::sin(2.0 * kPi * gx / 13.0) + 42.0 * std::cos(2.0 * kPi * gy / 11.0);
							const double vMid = 2048.0
								+ 880.0 * std::sin(2.0 * kPi * (gx / 9.0 + gy / 11.0))
								+ 520.0 * std::cos(2.0 * kPi * (gx / 4.5 - gy / 5.5));
							const double vWtw = 3930.0 + 75.0 * std::sin(2.0 * kPi * gx / 13.0) + 60.0 * std::cos(2.0 * kPi * gy / 11.0);
							const double tMid = smoothstep(17.0, 23.0, gy);
							const double tWtw = smoothstep(41.0, 47.0, gy);
							const double val = (vBtb + (vMid - vBtb) * tMid) * (1.0 - tWtw) + vWtw * tWtw;
							p.at(x, y) = (std::max)(4.0, (std::min)(4090.0, val));
						}
					}
					return p;
				};

				const TdV2Plane mCur12  = render12BitScene(1.0 * camDx, 1.0 * camDy);
				const TdV2Plane mPrev12 = render12BitScene(0.0 * camDx, 0.0 * camDy);
				const TdV2Plane mNext12 = render12BitScene(2.0 * camDx, 2.0 * camDy);

				// Physically self-consistent 12-bit coding damage & step prior:
				// noise12 = 32.0 (var = 1024 code^2), estimatedStepDelta = 96.0 with zeroCoeffFraction = 0.35
				// -> A2 totalVar = 977.1 code^2, matching injected coding damage cleanly under A3_ConservativeMin!
				const double noise12 = 32.0;
				const TdV2Plane cur12  = AddCodingDamage(mCur12,  noise12, 7120u, 0.0, full);
				const TdV2Plane prev12 = AddCodingDamage(mPrev12, 4.0,     7121u, 0.0, full);
				const TdV2Plane next12 = AddCodingDamage(mNext12, 4.0,     7122u, 0.0, full);

				FrameProcessInput in12;
				in12.seq = 712;
				in12.receivedY = cur12;
				in12.hasCleanSplit = true;
				in12.cleanY = cur12;
				in12.activeRect = full;
				in12.prevPeak = { &prev12, &prevMf, false };
				in12.nextPeak = { &next12, &nextMf, false };
				in12.hasStepPrior = true;
				in12.estimatedStepDelta = 96.0;
				in12.deadZonePhi = kDeadZonePhiInter;
				in12.zeroCoeffFraction = 0.35;

				// 1. Reference FP32 GPU vs CPU at 12-bit: parity <= DepthScale(12) * 1e-3 = 4e-3 codes!
				Config cfgRef12 = MakePreset(Preset::Reference, Mode::On);
				cfgRef12.sourceBits = 12;
				cfgRef12.enableLongAnchor = false;
				cfgRef12.enableCarryForward = false;
				TdV2ReferenceEngine cpuRef12Eng(cfgRef12);
				GpuEngineGuard gpuRef12Guard(ctx.gpu, cfgRef12);
				const FrameProcessResult cpuRef12 = cpuRef12Eng.ProcessFrame(in12, nullptr);
				const GpuProcessResult gpuRef12 = gpuRef12Guard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in12, nullptr, nullptr);
				Assert::IsTrue(gpuRef12.succeeded, L"H7b: 12-bit Reference GPU failed");
				const double ref12Tol = DepthScale(12) * kGpuCpuParityTol; // 4e-3 12-bit codes
				const double ref12Err = MaxAbsDiffFull(gpuRef12.outputY, cpuRef12.outputY);
				Assert::IsTrue(ref12Err <= ref12Tol,
					FormatMsg("H7b: 12-bit Reference |GPU-CPU|=%.6f > %.6f", ref12Err, ref12Tol).c_str());

				// 2. RealTime FP32 GPU vs CPU at 12-bit on compact ScratchArena: active repair + BTB/WTW preserved!
				Config cfgRt12 = MakePreset(Preset::RealTime, Mode::On);
				cfgRt12.sourceBits = 12;
				cfgRt12.enableLongAnchor = false;
				cfgRt12.enableCarryForward = false;
				TdV2ReferenceEngine cpuRt12Eng(cfgRt12);
				GpuEngineGuard gpuRt12Guard(ctx.gpu, cfgRt12);
				const FrameProcessResult cpuRt12 = cpuRt12Eng.ProcessFrame(in12, nullptr);
				rtArena.BeginFrame();
				const GpuProcessResult gpuRt12 = gpuRt12Guard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in12, &rtArena, nullptr);
				Assert::IsTrue(gpuRt12.succeeded && !gpuRt12.scratchShort, L"H7b: 12-bit RealTime GPU failed");
				AssertAllFinitePlane(gpuRt12.outputY, L"H7b: 12-bit RealTime outputY must be finite");

				// PROD-9.3: Both CPU and GPU 12-bit RealTime execute production HalfResLowBandSplit -> parity <= ref12Tol (4e-3)!
				const TdV2Plane cur12Err = SubtractPlanes(cur12, mCur12);
				const ThreeBandPlanes cur12ErrFull = DecomposeActiveBands(cur12Err, full);
				TdV2Plane cur12ErrSc05L, cur12ErrSc05D3;
				HalfResLowBandSplit(cur12Err, full, cur12ErrSc05L, cur12ErrSc05D3);
				const double sc05Diff12Rmse = std::sqrt(PlaneMse(cur12ErrSc05L, cur12ErrFull.L, full));
				Assert::IsTrue(sc05Diff12Rmse > 1e-3, L"H7b: 12-bit SC-05 L-band transfer error must be non-trivial");

				const double base12Rmse = std::sqrt(PlaneMse(cur12, mCur12, full));
				const double rt12Rmse   = std::sqrt(PlaneMse(gpuRt12.outputY, mCur12, full));
				const double rt12VsCpu  = std::sqrt(PlaneMse(gpuRt12.outputY, cpuRt12.outputY, full));
				Assert::IsTrue(rt12Rmse < base12Rmse * 0.75,
					FormatMsg("H7b: 12-bit RealTime failed to repair moving BTB/WTW (out=%.2f vs base=%.2f)", rt12Rmse, base12Rmse).c_str());
				Assert::IsTrue(rt12VsCpu <= ref12Tol,
					FormatMsg("H7b: 12-bit RealTime GPU vs CPU RMSE=%.6f > ref12Tol %.6f", rt12VsCpu, ref12Tol).c_str());

				// Verify BTB (< 256) and WTW (> 3760) are genuinely preserved in the moving output (not studio-clamped!).
				double minBtbOut = 1e9, maxWtwOut = -1e9;
				for (int y = 2; y < 16; ++y)
					for (int x = 4; x < w - 4; ++x)
						minBtbOut = (std::min)(minBtbOut, gpuRt12.outputY.at(x, y));
				for (int y = 48; y < h - 2; ++y)
					for (int x = 4; x < w - 4; ++x)
						maxWtwOut = (std::max)(maxWtwOut, gpuRt12.outputY.at(x, y));
				Assert::IsTrue(minBtbOut < 180.0, FormatMsg("H7b: 12-bit BTB clipped (min=%.1f >= 180)", minBtbOut).c_str());
				Assert::IsTrue(maxWtwOut > 3950.0, FormatMsg("H7b: 12-bit WTW clipped (max=%.1f <= 3950)", maxWtwOut).c_str());

				// 3. REAL FORCED-FP16 FUSION & STUDIO-CLAMP NEGATIVE CONTROLS (Rule 3) on the EXACT SAME 12-bit frames:
				//    (i) Forced-FP16 M/H band storage inside actual Wiener solve + band recomposition (modeling pre-fix RG16F!)
				//        diverges from exact FP64 recomposition by >= 0.15 codes (> 35x worse than FP32 GPU <= 4e-3)!
				{
					TdV2Plane wPrev12, wNext12;
					std::vector<uint8_t> vp12, vn12;
					WarpCleanReference(prev12, cur12, full, prevMf.vx, prevMf.vy, cw, ch, 16, wPrev12, vp12, nullptr);
					WarpCleanReference(next12, cur12, full, nextMf.vx, nextMf.vy, cw, ch, 16, wNext12, vn12, nullptr);
					const ThreeBandPlanes bCur = DecomposeActiveBands(cur12, full);
					const ThreeBandPlanes bPrev = DecomposeActiveBands(wPrev12, full);
					const ThreeBandPlanes bNext = DecomposeActiveBands(wNext12, full);

					TdV2Plane outFp64 = cur12;
					TdV2Plane outFp16 = cur12;
					const BandWhiteNoiseGains bg12 = ComputeBandWhiteNoiseGains();
					const RoundingCellStats a2_12 = ComputeRoundingCellStats(96.0, kDeadZonePhiInter, 0.35);

					auto runBandFusion = [&](bool quantizeMhToFp16, TdV2Plane& dstOut)
					{
						auto qMh = [&](double v, int b) { return (quantizeMhToFp16 && b >= 1) ? SimulateFp16Quantize(v) : v; };
						for (int cy = 0; cy < ch; ++cy)
						{
							for (int cx = 0; cx < cw; ++cx)
							{
								for (int b = 0; b < 3; ++b)
								{
									const TdV2Plane& cP = (b == 0) ? bCur.L : ((b == 1) ? bCur.M : bCur.H);
									const TdV2Plane& pP = (b == 0) ? bPrev.L : ((b == 1) ? bPrev.M : bPrev.H);
									const TdV2Plane& nP = (b == 0) ? bNext.L : ((b == 1) ? bNext.M : bNext.H);
									double C[2][2] = {};
									int cnt = 0;
									for (int y = cy * 16; y < (cy + 1) * 16; ++y)
									{
										for (int x = cx * 16; x < (cx + 1) * 16; ++x)
										{
											const size_t idx = static_cast<size_t>(y) * w + x;
											if (!vp12[idx] || !vn12[idx]) continue;
											const double d0 = qMh(cP.at(x, y), b) - qMh(pP.at(x, y), b);
											const double d1 = qMh(cP.at(x, y), b) - qMh(nP.at(x, y), b);
											C[0][0] += d0 * d0; C[0][1] += d0 * d1; C[1][1] += d1 * d1;
											++cnt;
										}
									}
									if (cnt <= 0) continue;
									const double invN = 1.0 / static_cast<double>(cnt);
									double cMat[kMaxBlendRefs][kMaxBlendRefs] = {};
									cMat[0][0] = C[0][0] * invN;
									cMat[0][1] = C[0][1] * invN;
									cMat[1][0] = C[0][1] * invN;
									cMat[1][1] = C[1][1] * invN;
									const double cA2 = a2_12.totalVar * ((b == 0) ? bg12.low : ((b == 1) ? bg12.mid : bg12.fine));
									const double cA1 = (std::max)(0.0, cMat[0][1]);
									const double cEst = (std::min)(cA1, cA2);
									double cVec[kMaxBlendRefs] = {};
									cVec[0] = (std::min)(cEst, cMat[0][0]);
									cVec[1] = (std::min)(cEst, cMat[1][1]);
									const BlendSolveResult sr = SolveConvexWeights(cMat, cVec, 2, kDefaultTraceRegScale, nullptr);
									if (sr.singular || sr.nonFiniteClosed) continue;
									for (int y = cy * 16; y < (cy + 1) * 16; ++y)
									{
										for (int x = cx * 16; x < (cx + 1) * 16; ++x)
										{
											const size_t idx = static_cast<size_t>(y) * w + x;
											if (!vp12[idx] || !vn12[idx]) continue;
											const double d0 = qMh(cP.at(x, y), b) - qMh(pP.at(x, y), b);
											const double d1 = qMh(cP.at(x, y), b) - qMh(nP.at(x, y), b);
											dstOut.at(x, y) -= (sr.weights[0] * d0 + sr.weights[1] * d1);
										}
									}
								}
							}
						}
					};
					runBandFusion(/*quantizeMhToFp16=*/false, outFp64);
					runBandFusion(/*quantizeMhToFp16=*/true,  outFp16);
					const double fp16FusionMaxErr = MaxAbsDiffFull(outFp16, outFp64);
					Assert::IsTrue(fp16FusionMaxErr >= 0.15,
						FormatMsg("H7b negative control: forced-FP16 M/H band fusion error=%.4f < 0.15 (>35x FP32 ref12Tol)",
							fp16FusionMaxErr).c_str());
				}
				//    (ii) Real studio-clamp engine negative control: running TdV2ReferenceEngine on studio-[256,3760]-clamped
				//         copies of cur12/prev12/next12 corrupts BTB/WTW output by > 150 codes vs unclipped GPU output!
				{
					auto clampStudio12 = [](const TdV2Plane& src) -> TdV2Plane
					{
						TdV2Plane c = src;
						for (double& v : c.v) v = (std::max)(256.0, (std::min)(3760.0, v));
						return c;
					};
					const TdV2Plane sCur12 = clampStudio12(cur12);
					const TdV2Plane sPrev12 = clampStudio12(prev12);
					const TdV2Plane sNext12 = clampStudio12(next12);
					FrameProcessInput sIn12 = in12;
					sIn12.receivedY = sCur12; sIn12.cleanY = sCur12;
					sIn12.prevPeak = { &sPrev12, &prevMf, false };
					sIn12.nextPeak = { &sNext12, &nextMf, false };
					TdV2ReferenceEngine studioEng(cfgRt12);
					const FrameProcessResult studioRes = studioEng.ProcessFrame(sIn12, nullptr);
					const double studioOutErr = MaxAbsDiffFull(studioRes.outputY, gpuRt12.outputY);
					Assert::IsTrue(studioOutErr > 150.0,
						FormatMsg("H7b negative control: studio-clamped engine output error=%.1f <= 150.0", studioOutErr).c_str());
				}

				// 4. High-bit-depth 18-bit FP32 overflow proof (sourceBits=18, peak=262143 > FP16 max 65504!):
				//    With RG16F, M/H bands > 65504 overflow to +/-Inf and kill focus veto / corrupt output!
				//    With FP32 RG32F, Preset::RealTime stays 100% finite with 0 nonFiniteCells!
				const double scale18 = DepthScale(18);
				const double dx18 = 2.0, dy18 = 1.0;
				const CellMotionField prevMf18 = CellMotionField::Uniform(cw, ch, -dx18, -dy18, -dx18, -dy18, RegionMotionClass::Camera);
				const CellMotionField nextMf18 = CellMotionField::Uniform(cw, ch, +dx18, +dy18, +dx18, +dy18, RegionMotionClass::Camera);
				TdV2Plane cur18(w, h, 0.0), prev18(w, h, 0.0), next18(w, h, 0.0);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double gxC = static_cast<double>(x) - dx18;
						const double gyC = static_cast<double>(y) - dy18;
						const double gxP = static_cast<double>(x);
						const double gyP = static_cast<double>(y);
						const double gxN = static_cast<double>(x) - 2.0 * dx18;
						const double gyN = static_cast<double>(y) - 2.0 * dy18;
						auto sample18 = [](double gx, double gy)
						{
							// Sum of period-4 orthogonal sinusoids under integer pan (2, 1):
							// stays strictly inside valid 18-bit [8024..254120] while |H| peaks at ~86,651 > FP16 max 65,504 on ~480 px!
							return 131072.0 + 110000.0 * 0.55 * (std::sin(2.0 * kPi * gx / 4.0) + std::cos(2.0 * kPi * gy / 4.0));
						};
						cur18.at(x, y)  = sample18(gxC, gyC) + 8.0 * scale18 * std::sin(static_cast<double>(x * 7 + y * 13));
						prev18.at(x, y) = sample18(gxP, gyP);
						next18.at(x, y) = sample18(gxN, gyN);
					}
				}
				const ThreeBandPlanes bands18 = DecomposeActiveBands(cur18, full);
				size_t fp16OverflowPx = 0;
				for (size_t i = 0; i < cur18.v.size(); ++i)
				{
					if (!std::isfinite(SimulateFp16Quantize(bands18.M.v[i])) ||
					    !std::isfinite(SimulateFp16Quantize(bands18.H.v[i])))
					{
						++fp16OverflowPx;
					}
				}
				Assert::IsTrue(fp16OverflowPx > 50u,
					FormatMsg("H7b negative control: 18-bit M/H bands must overflow FP16 (>50 px), got %.0f",
						static_cast<double>(fp16OverflowPx)).c_str());

				Config cfgRt18 = MakePreset(Preset::RealTime, Mode::On);
				cfgRt18.sourceBits = 18;
				cfgRt18.enableLongAnchor = false;
				cfgRt18.enableCarryForward = false;
				FrameProcessInput in18 = in12;
				in18.seq = 718;
				in18.receivedY = cur18;
				in18.cleanY = cur18;
				in18.prevPeak = { &prev18, &prevMf18, false };
				in18.nextPeak = { &next18, &nextMf18, false };
				in18.estimatedStepDelta = 24.0 * scale18;

				GpuEngineGuard gpuRt18Guard(ctx.gpu, cfgRt18);
				StandInRegistry si18;
				rtArena.BeginFrame();
				const GpuProcessResult gpuRt18 = gpuRt18Guard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in18, &rtArena, &si18);
				Assert::IsTrue(gpuRt18.succeeded && !gpuRt18.scratchShort, L"H7b: 18-bit RealTime FP32 GPU failed");
				AssertAllFinitePlane(gpuRt18.outputY, L"H7b: 18-bit RealTime FP32 outputY must be 100% finite (zero FP16 overflow!)");
				AssertAllFiniteTdMaps(gpuRt18.tdMaps, L"H7b: 18-bit RealTime FP32 tdMaps must be 100% finite");
				Assert::AreEqual(static_cast<size_t>(0u), gpuRt18.nonFiniteCells,
					L"H7b: 18-bit RealTime FP32 must report 0 nonFiniteCells (no RG16F Inf overflow)");
				Assert::IsFalse(si18.IsActive(StandInKind::NonFiniteClosure),
					L"H7b: 18-bit RealTime FP32 must NOT trip NonFiniteClosure");
				// L2 non-vacuity: verify 18-bit FP32 GPU RealTime performed genuine non-zero repair (not a no-op)!
				const double peakDelta18 = MaxAbsPlane(gpuRt18.tdDelta, full);
				Assert::IsTrue(peakDelta18 > 1.0 * scale18,
					FormatMsg("H7b L2 non-vacuity: 18-bit FP32 GPU RealTime |delta|=%.1f <= %.1f (no-op?)",
						peakDelta18, 1.0 * scale18).c_str());
			}

			// ---- Part C (HIGH-5): Two-Seed Planted Grain (15% Leak, 2 Consecutive Frames, Full Authoritative Bar + Layer-2-Off GPU Negative Control!) ----
			{
				const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
				const ActiveRect full = ActiveRect::Full(w, h);
				const ActiveRect interior{ 8, 8, w - 8, h - 8 };
				const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

				const TdV2Plane masterClean = RenderScene(w, h, 0.0, 0.0);
				const TdV2Plane prevCleanTrue = AddCodingDamage(masterClean, 0.8, 7202u, 0.0, full);
				const TdV2Plane nextCleanTrue = AddCodingDamage(masterClean, 0.8, 7203u, 0.0, full);

				// Genuine L+M band compression wear on two consecutive valley frames so compression error lives in L/M
				// while 15%-leaked film grain lives predominantly in H (testing Layer-2 grain-leak budget on GPU RealTime!).
				auto addLowMidCodingWear = [&](const TdV2Plane& m, double rawSigma, uint32_t seed) -> TdV2Plane
				{
					const TdV2Plane whiteNoise = AddCodingDamage(TdV2Plane(w, h, 0.0), rawSigma, seed, 0.0, full);
					const ThreeBandPlanes nb = DecomposeActiveBands(whiteNoise, full);
					TdV2Plane out = m;
					for (size_t i = 0; i < n; ++i)
						out.v[i] = m.v[i] + nb.L.v[i] + nb.M.v[i];
					return out;
				};
				const TdV2Plane f0CleanTrue = addLowMidCodingWear(masterClean, 12.0, 7200u);
				const TdV2Plane f1CleanTrue = addLowMidCodingWear(masterClean, 12.0, 7201u);

				std::mt19937 gRng(7210u);
				const double grainSigma = 14.0;
				std::normal_distribution<double> gDist(0.0, grainSigma);
				std::vector<double> prevOwnGrain(n), ownGrain(n), foreignGrainPrev(n), foreignGrainNext(n);
				TdV2Plane f0Received(w, h, 0.0), f1Received(w, h, 0.0);
				for (size_t i = 0; i < n; ++i)
				{
					prevOwnGrain[i] = gDist(gRng);
					ownGrain[i] = gDist(gRng);
					foreignGrainPrev[i] = gDist(gRng);
					foreignGrainNext[i] = gDist(gRng);
					f0Received.v[i] = f0CleanTrue.v[i] + prevOwnGrain[i];
					f1Received.v[i] = f1CleanTrue.v[i] + ownGrain[i];
				}

				// Realistic >= 10% imperfect grain separation (leak = 15% of own & foreign grain left in clean planes!).
				const double leak = 0.15;
				TdV2Plane f0CleanImp(w, h, 0.0), f1CleanImp(w, h, 0.0), prevCleanImp(w, h, 0.0), nextCleanImp(w, h, 0.0);
				for (size_t i = 0; i < n; ++i)
				{
					f0CleanImp.v[i]   = f0CleanTrue.v[i]   + leak * prevOwnGrain[i];
					f1CleanImp.v[i]   = f1CleanTrue.v[i]   + leak * ownGrain[i];
					prevCleanImp.v[i] = prevCleanTrue.v[i] + leak * foreignGrainPrev[i];
					nextCleanImp.v[i] = nextCleanTrue.v[i] + leak * foreignGrainNext[i];
				}
				const double leakedVar = (leak * grainSigma) * (leak * grainSigma);
				const std::vector<double> retainedVar(static_cast<size_t>(cw) * static_cast<size_t>(ch), leakedVar);

				Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
				cfgRt.enableLongAnchor = false;
				cfgRt.enableCarryForward = true;
				cfgRt.pixelBoundKappa = 3.0;
				cfgRt.enableJointCrossBandBound = false;
				cfgRt.enableA2eEmpiricalPrior = false;
				cfgRt.enableEmpiricalBayesShrinkage = false;
				cfgRt.enableBandDependentPool = false;

				auto makeGrainFrame = [&](uint64_t seq, const TdV2Plane& rec, const TdV2Plane& cln, bool withLayer2, bool withCarry)
				{
					FrameProcessInput gIn;
					gIn.seq = seq;
					gIn.receivedY = rec;
					gIn.hasCleanSplit = true;
					gIn.cleanY = cln;
					if (withLayer2)
						gIn.retainedGrainVar = retainedVar;
					gIn.activeRect = full;
					gIn.prevPeak = { &prevCleanImp, &stillMf, false };
					gIn.nextPeak = { &nextCleanImp, &stillMf, false };
					if (withCarry)
					{
						gIn.hasCarryMotion = true;
						gIn.carryMotion = stillMf;
					}
					gIn.hasStepPrior = true;
					gIn.estimatedStepDelta = 28.0;
					gIn.deadZonePhi = kDeadZonePhiInter;
					gIn.zeroCoeffFraction = 0.35;
					return gIn;
				};

				// 1. MANDATORY SAME-INPUT NEGATIVE CONTROL (Rule 3 / HIGH-5):
				//    Run the EXACT SAME 15%-leaked clean frames on GPU RealTime with Layer-2 disabled (retainedGrainVar empty):
				//    MUST FAIL the authoritative grain preservation bar!
				{
					GpuEngineGuard noL2Guard(ctx.gpu, cfgRt);
					rtArena.BeginFrame();
					const GpuProcessResult r0NoL2 = noL2Guard.engine.ProcessFrame(
						ctx.gpu, ctx.dispatch, makeGrainFrame(710, f0Received, f0CleanImp, false, false), &rtArena, nullptr);
					Assert::IsTrue(r0NoL2.succeeded && !r0NoL2.scratchShort, L"Layer-2-off negative control frame 0 failed");
					rtArena.BeginFrame();
					const GpuProcessResult r1NoL2 = noL2Guard.engine.ProcessFrame(
						ctx.gpu, ctx.dispatch, makeGrainFrame(711, f1Received, f1CleanImp, false, true), &rtArena, nullptr);
					Assert::IsTrue(r1NoL2.succeeded && !r1NoL2.scratchShort, L"Layer-2-off negative control frame 1 failed");

					std::vector<double> prevResNoL2(n);
					for (size_t i = 0; i < n; ++i)
						prevResNoL2[i] = r0NoL2.outputY.v[i] - masterClean.v[i];
					const auto noL2Rep = EvaluateGrainTransfer(
						masterClean.v.data(), ownGrain.data(), foreignGrainPrev.data(), r1NoL2.outputY.v.data(), n,
						prevResNoL2.data(), prevOwnGrain.data());
					Assert::IsTrue(noL2Rep.valid && noL2Rep.lag1Evaluated,
						L"Negative control: Layer-2-off grain regression + lag-1 must be valid");
					Assert::IsFalse(noL2Rep.passesAuthoritativeBar,
						FormatMsg("Negative control failed: Layer-2-off GPU on 15%%-leaked clean passed bar (betaOwn=%.4f, betaFor=%.4f)",
							noL2Rep.betaOwn, noL2Rep.betaForeign).c_str());
				}

				// 2. PROTECTED GPU Preset::RealTime (2 consecutive frames with Layer-2 retainedGrainVar enabled):
				//    MUST pass clean-layer repair AND FULL authoritative grain bar (lag1Evaluated == true)!
				{
					GpuEngineGuard rtGuard(ctx.gpu, cfgRt);
					rtArena.BeginFrame();
					const GpuProcessResult gRes0 = rtGuard.engine.ProcessFrame(
						ctx.gpu, ctx.dispatch, makeGrainFrame(720, f0Received, f0CleanImp, true, false), &rtArena, nullptr);
					Assert::IsTrue(gRes0.succeeded && !gRes0.scratchShort, L"RealTime two-seed grain frame 0 failed");
					rtArena.BeginFrame();
					const GpuProcessResult gRes1 = rtGuard.engine.ProcessFrame(
						ctx.gpu, ctx.dispatch, makeGrainFrame(721, f1Received, f1CleanImp, true, true), &rtArena, nullptr);
					Assert::IsTrue(gRes1.succeeded && !gRes1.scratchShort, L"RealTime two-seed grain frame 1 failed");
					AssertAllFinitePlane(gRes1.outputY, L"RealTime grain outputY must be finite");
					AssertAllFinitePlane(gRes1.outputClean, L"RealTime grain outputClean must be finite");

					// Clean-layer L+M coding wear genuinely repaired vs independent masterClean (isolate clean delta
					// without the intentionally preserved 15%-leaked H-band grain floor inside f1CleanImp / outputClean):
					TdV2Plane repairedTrueClean(w, h, 0.0);
					for (size_t i = 0; i < n; ++i)
						repairedTrueClean.v[i] = f1CleanTrue.v[i] + (gRes1.outputClean.v[i] - f1CleanImp.v[i]);
					const double cleanBaseRmse = std::sqrt(PlaneMse(f1CleanTrue, masterClean, interior));
					const double cleanOutRmse  = std::sqrt(PlaneMse(repairedTrueClean, masterClean, interior));
					Assert::IsTrue(cleanOutRmse < cleanBaseRmse * 0.72,
						FormatMsg("RealTime failed to repair clean coding wear: out=%.3f vs base=%.3f",
							cleanOutRmse, cleanBaseRmse).c_str());

					// Full authoritative grain bar across 2 consecutive frames (scored strictly vs independent masterClean!):
					std::vector<double> prevResMaster(n);
					for (size_t i = 0; i < n; ++i)
						prevResMaster[i] = gRes0.outputY.v[i] - masterClean.v[i];
					const auto rtRepPrev = EvaluateGrainTransfer(
						masterClean.v.data(), ownGrain.data(), foreignGrainPrev.data(), gRes1.outputY.v.data(), n,
						prevResMaster.data(), prevOwnGrain.data());
					const auto rtRepNext = EvaluateGrainTransfer(
						masterClean.v.data(), ownGrain.data(), foreignGrainNext.data(), gRes1.outputY.v.data(), n,
						prevResMaster.data(), prevOwnGrain.data());
					Assert::IsTrue(rtRepPrev.valid && rtRepNext.valid && rtRepPrev.lag1Evaluated && rtRepNext.lag1Evaluated,
						L"RealTime 2-frame grain regression + lag-1 must be valid");
					Assert::IsTrue(rtRepPrev.passesAuthoritativeBar,
						FormatMsg("RealTime 15%%-leak GPU failed authoritative bar (betaOwn=%.4f, betaFor=%.4f)",
							rtRepPrev.betaOwn, rtRepPrev.betaForeign).c_str());
					Assert::IsTrue(rtRepNext.passesAuthoritativeBar,
						FormatMsg("RealTime 15%%-leak GPU failed authoritative bar vs next (stdRatio=%.4f, lag1Rise=%.4f)",
							rtRepNext.stdRatio, rtRepNext.lag1Rise).c_str());
					Assert::IsTrue(rtRepPrev.betaOwn >= kGrainBarMinBetaOwn);
					Assert::IsTrue(std::fabs(rtRepPrev.betaForeign) <= kGrainBarMaxBetaForeign);
					Assert::IsTrue(std::fabs(rtRepNext.betaForeign) <= kGrainBarMaxBetaForeign);
					Assert::IsTrue(std::fabs(rtRepPrev.stdRatio - 1.0) <= kGrainBarMaxRmsError);
					Assert::IsTrue(rtRepPrev.lag1Rise <= kGrainBarMaxLag1Rise);
				}
			}

			// ---- Part D (Full-Diff HIGH-1): Full All-Band Rack-Focus Veto + GPU BokehMode::Untouched vs LowBandCellOnly Parity ----
			{
				// Dedicated interior rack-focus fixture: sharp periodic bars on prev/next in interior cell (1, 1)
				// ([16..32) x [16..32)) vs optically defocused sigma=4.5 counterpart in curClean -> Parseval
				// rack-focus veto MUST fire on ALL bands (kBandMask == 0) under compact RealTime!
				const ActiveRect full = ActiveRect::Full(w, h);
				const ActiveRect rfRect{ 16, 16, 32, 32 };
				const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

				TdV2Plane curRf = RenderScene(w, h, 0.0, 0.0);
				TdV2Plane prevRf = curRf;
				TdV2Plane nextRf = curRf;

				auto sharpRf = [](double lx, double ly) -> double
				{
					const double env = (lx < 8.0) ? 340.0 : 580.0;
					return env + 120.0 * std::sin(2.0 * kPi * lx / 8.0) + 40.0 * std::cos(2.0 * kPi * ly / 8.0);
				};
				const double blurSigma = 4.5;
				const double invDenom = 1.0 / (std::sqrt(2.0) * blurSigma);
				const double atten = std::exp(-2.0 * kPi * kPi * blurSigma * blurSigma / 64.0);
				for (int y = 12; y < 36; ++y)
				{
					for (int x = 12; x < 36; ++x)
					{
						const double lx = static_cast<double>(x - 16);
						const double ly = static_cast<double>(y - 16);
						const double sVal = sharpRf(lx, ly);
						prevRf.at(x, y) = sVal;
						nextRf.at(x, y) = sVal;
						const double envBlur = 340.0 + 240.0 * 0.5 * (1.0 + std::erf((lx - 8.0) * invDenom));
						const double barsBlur = atten * (120.0 * std::sin(2.0 * kPi * lx / 8.0) + 40.0 * std::cos(2.0 * kPi * ly / 8.0));
						curRf.at(x, y) = envBlur + barsBlur;
					}
				}

				FrameProcessInput rfIn;
				rfIn.seq = 730;
				rfIn.receivedY = curRf;
				rfIn.hasCleanSplit = true;
				rfIn.cleanY = curRf;
				rfIn.activeRect = full;
				rfIn.prevPeak = { &prevRf, &stillMf, false };
				rfIn.nextPeak = { &nextRf, &stillMf, false };
				rfIn.hasStepPrior = true;
				rfIn.estimatedStepDelta = 16.0;
				rfIn.deadZonePhi = kDeadZonePhiInter;
				rfIn.zeroCoeffFraction = 0.35;

				Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
				cfgRt.enableLongAnchor = false;
				GpuEngineGuard rtGuard(ctx.gpu, cfgRt);

				rtArena.BeginFrame();
				const GpuProcessResult rfRes = rtGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, rfIn, &rtArena, nullptr);
				Assert::IsTrue(rfRes.succeeded && !rfRes.scratchShort, L"RealTime rack-focus ProcessFrame failed");
				Assert::IsTrue(rfRes.focusVetoCells >= 1u,
					FormatMsg("RealTime rack-focus veto failed to fire (focusVetoCells=%.0f)",
						static_cast<double>(rfRes.focusVetoCells)).c_str());

				// Full-Diff HIGH-1: rack-focus (focusChange == true) MUST hard-veto ALL 3 bands (kBandMask == 0)
				// and keep full-plane drift < 1.0 code!
				const size_t rfCellIdx = 1u * static_cast<size_t>(cw) + 1u;
				const int rfBandMask = static_cast<int>(std::lround(rfRes.tdMaps[rfCellIdx].f[TdMapsView::kBandMask]));
				Assert::AreEqual(0, rfBandMask,
					L"RealTime TdMaps kBandMask must be 0 (ALL bands L/M/H vetoed on rack-focus cell (1, 1))");

				// NEGATIVE CONTROL (Rack-focus): Naive unprotected temporal average corrupts defocused cell > 20 codes!
				TdV2Plane naiveAvg(w, h, 0.0);
				for (size_t i = 0; i < naiveAvg.v.size(); ++i)
					naiveAvg.v[i] = (curRf.v[i] + prevRf.v[i] + nextRf.v[i]) / 3.0;
				const double naiveFullCorrupt = std::sqrt(PlaneMse(naiveAvg, curRf, rfRect));
				const double rtFullDrift      = std::sqrt(PlaneMse(rfRes.outputClean, curRf, rfRect));
				Assert::IsTrue(naiveFullCorrupt > 20.0,
					FormatMsg("Negative control failed: naive rack-focus full-plane corruption=%.2f <= 20.0", naiveFullCorrupt).c_str());
				Assert::IsTrue(rtFullDrift < 1.0,
					FormatMsg("RealTime rack-focus full-plane drift=%.3f >= 1.0 despite all-band veto", rtFullDrift).c_str());

				// Matched-focus BokehMode::Untouched vs BokehMode::LowBandCellOnly GPU==CPU parity (Q4 / Full-Diff HIGH-1):
				// All 3 frames share the SAME optically defocused blurred step edge (sigma=3.5 -> isDefocused==true, focusChange==false)
				// while cur carries low-frequency L-band coding wear (+18-code wave in L).
				TdV2Plane bokehBase(w, h, 0.0);
				const double bSig = 3.5;
				const double bInv = 1.0 / (std::sqrt(2.0) * bSig);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						bokehBase.at(x, y) = 340.0 + 240.0 * 0.5 * (1.0 + std::erf((static_cast<double>(x) - 32.0) * bInv));

				TdV2Plane lWearRaw(w, h, 0.0);
				std::mt19937 bRng(7350u);
				std::normal_distribution<double> bDist(0.0, 28.0);
				for (double& v : lWearRaw.v) v = bDist(bRng);
				const ThreeBandPlanes lWearBands = DecomposeActiveBands(lWearRaw, full);
				TdV2Plane bokehCur = bokehBase;
				for (size_t i = 0; i < bokehCur.v.size(); ++i)
					bokehCur.v[i] += lWearBands.L.v[i];

				std::vector<uint8_t> bokehMap(static_cast<size_t>(cw * ch), 1u);
				FrameProcessInput bIn;
				bIn.seq = 735;
				bIn.receivedY = bokehCur;
				bIn.hasCleanSplit = true;
				bIn.cleanY = bokehCur;
				bIn.activeRect = full;
				bIn.prevPeak = { &bokehBase, &stillMf, false };
				bIn.nextPeak = { &bokehBase, &stillMf, false };
				bIn.explicitDefocusedCells = &bokehMap;
				bIn.hasStepPrior = true;
				bIn.estimatedStepDelta = 16.0;
				bIn.deadZonePhi = kDeadZonePhiInter;
				bIn.zeroCoeffFraction = 0.35;

				const ActiveRect bokehEdgeCell{ 16, 16, 48, 48 };
				const size_t bokehCellIdx = 1u * static_cast<size_t>(cw) + 1u;

				// (a) BokehMode::Untouched: GPU matches CPU <= 1e-3, kBandMask == 0 on defocused bokeh cell, delta == 0.0!
				{
					Config cfgUnt = MakePreset(Preset::Reference, Mode::On);
					cfgUnt.bokehMode = BokehMode::Untouched;
					cfgUnt.enableLongAnchor = false;
					TdV2ReferenceEngine cpuUnt(cfgUnt);
					GpuEngineGuard gpuUnt(ctx.gpu, cfgUnt);
					const FrameProcessResult cU = cpuUnt.ProcessFrame(bIn, nullptr);
					const GpuProcessResult gU = gpuUnt.engine.ProcessFrame(ctx.gpu, ctx.dispatch, bIn, nullptr, nullptr);
					AssertCpuGpuFrameParity(cU, gU, bokehCur, bokehCur, full, "Bokeh-Untouched");
					Assert::AreEqual(0, static_cast<int>(std::lround(gU.tdMaps[bokehCellIdx].f[TdMapsView::kBandMask])),
						L"BokehMode::Untouched must veto ALL bands (kBandMask == 0) on defocused cell");
					Assert::AreEqual(0.0, MaxAbsPlane(gU.tdDelta, ActiveRect{ 16, 16, 32, 32 }),
						L"BokehMode::Untouched must keep defocused cell delta == 0.0");
				}
				// (b) BokehMode::LowBandCellOnly: GPU matches CPU <= 1e-3, kBandMask == 1 (L-band ONLY; M/H == 0!), repairs L!
				{
					Config cfgLow = MakePreset(Preset::Reference, Mode::On);
					cfgLow.bokehMode = BokehMode::LowBandCellOnly;
					cfgLow.enableLongAnchor = false;
					TdV2ReferenceEngine cpuLow(cfgLow);
					GpuEngineGuard gpuLow(ctx.gpu, cfgLow);
					const FrameProcessResult cL = cpuLow.ProcessFrame(bIn, nullptr);
					const GpuProcessResult gL = gpuLow.engine.ProcessFrame(ctx.gpu, ctx.dispatch, bIn, nullptr, nullptr);
					AssertCpuGpuFrameParity(cL, gL, bokehCur, bokehCur, full, "Bokeh-LowBandCellOnly");
					const int bMaskLow = static_cast<int>(std::lround(gL.tdMaps[bokehCellIdx].f[TdMapsView::kBandMask]));
					Assert::AreEqual(1, bMaskLow,
						L"BokehMode::LowBandCellOnly must allow ONLY L-band (kBandMask == 1, M/H == 0) on defocused cell");
					Assert::IsTrue(MaxAbsPlane(gL.tdDelta, bokehEdgeCell) > 0.5,
						L"BokehMode::LowBandCellOnly must actively repair L-band coding wear (> 0.5 codes)");
				}

				Assert::AreEqual(static_cast<uint64_t>(0u), rtArena.NestedScopes(),
					L"RealTime ScratchArena must finish with NestedScopes == 0");
			}
			ctx.AssertCleanLog("RealTimeCompactBandPathPreservesBtbWtwGrainFocusAndCutsVram");
		}

		// =========================================================================
		// 8. TD-S5-OPT: ProcessFrameGpu Zero-Copy Parity (Seed + Active K=3 + Shadow
		//    with outputYTex=nullptr) & Cached ApplyChromaDeltaGpu Reuse with
		//    0-Dispatch All-Zero Fast Path + Un-Bypassed M-NEW-1 NaN Closure
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ProcessFrameGpuZeroCopyAndCachedChromaReuseMatchCpuWrapper)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProcessFrameGpuZeroCopyAndCachedChromaReuseMatchCpuWrapper)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			// RAII guard for caller-owned pl_tex resources (always destroyed BEFORE WarpGpuContext tears down pl_d3d11!).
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

			const int w = 64;
			const int h = 64;
			const int cw = w / 16;
			const int ch = h / 16;
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtR32, L"R32F unsupported on WARP");
			Assert::IsNotNull(fmtRG32, L"RG32F unsupported on WARP");
			Assert::IsNotNull(fmtRGBA32, L"RGBA32F unsupported on WARP");
			const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, kTdMapsTexFormat);
			Assert::IsNotNull(fmtTdMaps, L"kTdMapsTexFormat (RGBA16F) unsupported on WARP");

			// =====================================================================
			// Part A: ProcessFrameGpu Zero-Copy vs ProcessFrame CPU Wrapper Parity
			// =====================================================================
			{
				OwnedTex inRecTex(ctx.gpu), inCleanTex(ctx.gpu), inPrevTex(ctx.gpu), inNextTex(ctx.gpu);
				OwnedTex outYTex(ctx.gpu), outCleanTex(ctx.gpu), outDeltaTex(ctx.gpu);
				OwnedTex outMapsTex(ctx.gpu), outDiagTex(ctx.gpu), outGuardTex(ctx.gpu), outWarpDiagTex(ctx.gpu);

				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inRecTex.tex, w, h, fmtR32, true, false, true, false), L"inRecTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inCleanTex.tex, w, h, fmtR32, true, false, true, false), L"inCleanTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inPrevTex.tex, w, h, fmtR32, true, false, true, false), L"inPrevTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inNextTex.tex, w, h, fmtR32, true, false, true, false), L"inNextTex alloc");

				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, true, true), L"outYTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCleanTex.tex, w, h, fmtR32, true, true, false, true), L"outCleanTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDeltaTex.tex, w, h, fmtRG32, true, true, false, true), L"outDeltaTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outMapsTex.tex, cw, 3 * ch, fmtTdMaps, true, true, false, true), L"outMapsTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDiagTex.tex, cw, ch, fmtRGBA32, true, true, false, true), L"outDiagTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outGuardTex.tex, cw, ch, fmtRG32, true, true, false, true), L"outGuardTex alloc");
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outWarpDiagTex.tex, cw, ch, fmtRG32, true, true, false, true), L"outWarpDiagTex alloc");

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = true;
				GpuEngineGuard wrapGuard(ctx.gpu, cfg);
				GpuEngineGuard zcGuard(ctx.gpu, cfg);

				// ---- Negative control (ProcessFrameGpu invalid input): null receivedYTex fails visibly ----
				{
					GpuFrameInput badIn;
					badIn.seq = 800;
					badIn.w = w;
					badIn.h = h;
					badIn.receivedYTex = nullptr;
					GpuFrameOutput badOut;
					StandInRegistry badSi;
					const bool ok = zcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, badIn, badOut, nullptr, &badSi);
					Assert::IsFalse(ok, L"Negative control: ProcessFrameGpu with null receivedYTex must return false");
					Assert::IsFalse(badOut.succeeded, L"Negative control: ProcessFrameGpu null receivedYTex must set succeeded=false");
					Assert::IsFalse(badOut.lastError.empty(), L"Negative control: ProcessFrameGpu null receivedYTex must set lastError");
					Assert::IsTrue(badSi.IsActive(StandInKind::GpuDispatchFailed),
						L"Negative control: ProcessFrameGpu null receivedYTex must engage GpuDispatchFailed");
				}

				// ---- Frame 1: Seed frame (no peaks -> establishes persistent GPU carryCleanTex_) ----
				ComplexSceneBundle f0 = BuildComplexFrame(0, 1.5, 0.5, /*stampSpecialRegions=*/false);
				FrameProcessInput wrapIn0 = MakeFrameInput(f0, 801, /*withPeaks=*/false, /*transformIdentified8x8=*/false);
				const GpuProcessResult wrapRes0 = wrapGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, wrapIn0, nullptr, nullptr);
				Assert::IsTrue(wrapRes0.succeeded && wrapGuard.engine.HasCarry(), L"Wrapper seed frame failed");

				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inRecTex.tex, f0.receivedY), L"Seed upload recY");
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inCleanTex.tex, f0.curClean), L"Seed upload cleanY");

				GpuFrameInput zcIn0;
				zcIn0.seq = 801;
				zcIn0.w = w;
				zcIn0.h = h;
				zcIn0.receivedYTex = inRecTex.tex;
				zcIn0.cleanYTex = inCleanTex.tex;
				zcIn0.hasCleanSplit = true;
				zcIn0.activeRect = f0.active;
				zcIn0.retainedGrainVar = f0.retainedGrainVar;
				zcIn0.hasStepPrior = true;
				zcIn0.estimatedStepDelta = 24.0;
				zcIn0.deadZonePhi = kDeadZonePhiInter;
				zcIn0.zeroCoeffFraction = 0.35;

				GpuFrameOutput zcOut0;
				zcOut0.outputYTex = outYTex.tex;
				zcOut0.outputCleanTex = outCleanTex.tex;
				zcOut0.tdDeltaTex = outDeltaTex.tex;
				zcOut0.tdMapsTex = outMapsTex.tex;
				zcOut0.readbackCellDiagnostics = true;

				Assert::IsTrue(zcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zcIn0, zcOut0, nullptr, nullptr),
					L"ProcessFrameGpu seed frame failed");
				Assert::IsTrue(zcOut0.succeeded, L"ProcessFrameGpu seed succeeded must be true");
				Assert::AreEqual(2, zcOut0.dispatchCount,
					L"ProcessFrameGpu seed frame with tdMapsTex must issue 2 dispatches (seed copy + cell zero)");
				Assert::AreEqual(static_cast<size_t>(cw * ch), zcOut0.tdMaps.size(),
					L"ProcessFrameGpu seed frame must populate out.tdMaps");
				Assert::IsTrue(zcGuard.engine.HasCarry(), L"ProcessFrameGpu seed frame must establish GPU carry");

				TdV2Plane zcSeedY, zcSeedClean;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outYTex.tex, w, h, zcSeedY), L"Download seed outY");
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outCleanTex.tex, w, h, zcSeedClean), L"Download seed outClean");
				Assert::IsTrue(MaxAbsDiffFull(zcSeedY, wrapRes0.outputY) <= 1e-4, L"Seed outputY zero-copy vs wrapper mismatch > 1e-4");
				Assert::IsTrue(MaxAbsDiffFull(zcSeedClean, wrapRes0.outputClean) <= 1e-4, L"Seed outputClean zero-copy vs wrapper mismatch > 1e-4");

				// ---- Frame 2: Active K=3 frame WITH carry + prevPeak + nextPeak + all special regions ----
				ComplexSceneBundle f1 = BuildComplexFrame(1, 1.5, 0.5, /*stampSpecialRegions=*/true);
				FrameProcessInput wrapIn1 = MakeFrameInput(f1, 802, /*withPeaks=*/true, /*transformIdentified8x8=*/false);
				StandInRegistry wrapSi1, zcSi1;
				const GpuProcessResult wrapRes1 = wrapGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, wrapIn1, nullptr, &wrapSi1);
				Assert::IsTrue(wrapRes1.succeeded && wrapRes1.carryUsed, L"Wrapper active K=3 frame failed");
				Assert::AreEqual(static_cast<size_t>(3u), wrapRes1.activeRefCount, L"Wrapper active frame must use K=3 refs");

				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inRecTex.tex, f1.receivedY), L"F1 upload recY");
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inCleanTex.tex, f1.curClean), L"F1 upload cleanY");
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inPrevTex.tex, f1.prevClean), L"F1 upload prevClean");
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inNextTex.tex, f1.nextClean), L"F1 upload nextClean");

				GpuFrameInput zcIn1 = zcIn0;
				zcIn1.seq = 802;
				zcIn1.activeRect = f1.active;
				zcIn1.prevPeak = { inPrevTex.tex, &f1.prevMf, false };
				zcIn1.nextPeak = { inNextTex.tex, &f1.nextMf, false };
				zcIn1.carryMotion = f1.carryMf;
				zcIn1.hasCarryMotion = true;
				zcIn1.retainedGrainVar = f1.retainedGrainVar;

				GpuFrameOutput zcOut1;
				zcOut1.outputYTex = outYTex.tex;
				zcOut1.outputCleanTex = outCleanTex.tex;
				zcOut1.tdDeltaTex = outDeltaTex.tex;
				zcOut1.tdMapsTex = outMapsTex.tex;
				zcOut1.diagFlagsTex = outDiagTex.tex;
				zcOut1.guardCellTex = outGuardTex.tex;
				zcOut1.warpDiagTex = outWarpDiagTex.tex;
				zcOut1.readbackCellDiagnostics = true;

				Assert::IsTrue(zcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zcIn1, zcOut1, nullptr, &zcSi1),
					L"ProcessFrameGpu active K=3 frame failed");
				Assert::IsTrue(zcOut1.succeeded && zcOut1.carryUsed, L"ProcessFrameGpu active frame must succeed and use carry");
				Assert::AreEqual(static_cast<size_t>(3u), zcOut1.activeRefCount, L"ProcessFrameGpu active frame must use K=3 refs");
				Assert::IsTrue(zcOut1.dispatchCount > 0, L"ProcessFrameGpu active frame must issue compute dispatches");

				TdV2Plane zcOutY1, zcOutClean1, zcDelta1;
				bool anyBound = false;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outYTex.tex, w, h, zcOutY1), L"Download F1 outY");
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outCleanTex.tex, w, h, zcOutClean1), L"Download F1 outClean");
				Assert::IsTrue(Detail::DownloadDeltaRG32F(ctx.gpu, outDeltaTex.tex, w, h, zcDelta1, anyBound), L"Download F1 tdDelta");

				// Parity within 1e-4 across outputY, outputClean, tdDelta, and tdMaps!
				Assert::IsTrue(MaxAbsDiffFull(zcOutY1, wrapRes1.outputY) <= 1e-4,
					FormatMsg("ProcessFrameGpu K=3 outputY diff=%.6f > 1e-4", MaxAbsDiffFull(zcOutY1, wrapRes1.outputY)).c_str());
				Assert::IsTrue(MaxAbsDiffFull(zcOutClean1, wrapRes1.outputClean) <= 1e-4,
					FormatMsg("ProcessFrameGpu K=3 outputClean diff=%.6f > 1e-4", MaxAbsDiffFull(zcOutClean1, wrapRes1.outputClean)).c_str());
				Assert::IsTrue(MaxAbsDiffFull(zcDelta1, wrapRes1.tdDelta) <= 1e-4,
					FormatMsg("ProcessFrameGpu K=3 tdDelta diff=%.6f > 1e-4", MaxAbsDiffFull(zcDelta1, wrapRes1.tdDelta)).c_str());
				Assert::IsTrue(MaxTdMapsDiff(zcOut1.tdMaps, wrapRes1.tdMaps) <= 1e-4,
					FormatMsg("ProcessFrameGpu K=3 tdMaps diff=%.6f > 1e-4", MaxTdMapsDiff(zcOut1.tdMaps, wrapRes1.tdMaps)).c_str());
				Assert::AreEqual(wrapRes1.focusVetoCells, zcOut1.focusVetoCells, L"ProcessFrameGpu focusVetoCells parity");
				Assert::AreEqual(wrapRes1.guardViolationCells, zcOut1.guardViolationCells, L"ProcessFrameGpu guardViolationCells parity");

				// Non-vacuity: active K=3 zero-copy repair materially modifies outputY (> 2.0 codes vs receivedY)!
				Assert::IsTrue(MaxAbsDiffRect(zcOutY1, f1.receivedY, f1.active) > 2.0,
					L"ProcessFrameGpu active K=3 repair must differ from receivedY by > 2.0 codes");
				Assert::IsTrue(MaxAbsPlane(zcDelta1, f1.active) > 2.0,
					L"ProcessFrameGpu active K=3 tdDelta must exceed 2.0 codes");

				// ---- Frame 3: Mode::Shadow with outputYTex == nullptr ----
				Config cfgShadow = cfg;
				cfgShadow.mode = Mode::Shadow;
				wrapGuard.engine.SetConfig(cfgShadow);
				zcGuard.engine.SetConfig(cfgShadow);

				FrameProcessInput wrapInSh = MakeFrameInput(f1, 803, /*withPeaks=*/true, /*transformIdentified8x8=*/false);
				const GpuProcessResult wrapResSh = wrapGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, wrapInSh, nullptr, nullptr);
				Assert::IsTrue(wrapResSh.succeeded, L"Wrapper Shadow frame failed");

				GpuFrameInput zcInSh = zcIn1;
				zcInSh.seq = 803;
				GpuFrameOutput zcOutSh;
				zcOutSh.outputYTex = nullptr; // Explicitly nullptr in Mode::Shadow!
				zcOutSh.outputCleanTex = outCleanTex.tex;
				zcOutSh.tdDeltaTex = outDeltaTex.tex;
				zcOutSh.tdMapsTex = outMapsTex.tex;
				zcOutSh.diagFlagsTex = outDiagTex.tex;
				zcOutSh.guardCellTex = outGuardTex.tex;
				zcOutSh.warpDiagTex = outWarpDiagTex.tex;
				zcOutSh.readbackCellDiagnostics = true;

				Assert::IsTrue(zcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zcInSh, zcOutSh, nullptr, nullptr),
					L"ProcessFrameGpu Mode::Shadow with outputYTex=nullptr must succeed");
				Assert::IsTrue(zcOutSh.succeeded && zcOutSh.dispatchCount > 0,
					L"ProcessFrameGpu Mode::Shadow must succeed with > 0 dispatches");

				TdV2Plane zcShClean, zcShDelta;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outCleanTex.tex, w, h, zcShClean), L"Download Shadow outClean");
				Assert::IsTrue(Detail::DownloadDeltaRG32F(ctx.gpu, outDeltaTex.tex, w, h, zcShDelta, anyBound), L"Download Shadow tdDelta");
				Assert::IsTrue(MaxAbsDiffFull(zcShClean, wrapResSh.outputClean) <= 1e-4, L"Shadow zero-copy outputClean diff > 1e-4");
				Assert::IsTrue(MaxAbsDiffFull(zcShDelta, wrapResSh.tdDelta) <= 1e-4, L"Shadow zero-copy tdDelta diff > 1e-4");
				Assert::IsTrue(MaxTdMapsDiff(zcOutSh.tdMaps, wrapResSh.tdMaps) <= 1e-4, L"Shadow zero-copy tdMaps diff > 1e-4");
				Assert::IsTrue(MaxAbsPlane(zcShDelta, f1.active) > 2.0, L"Shadow zero-copy tdDelta must remain non-vacuously active");
			}

			// =====================================================================
			// Part B: Repeated ApplyChromaDeltaGpu Across YUV & RGB (Cached Texture
			//         Reuse + 0-Dispatch All-Zero Finite Fast Path + M-NEW-1 NaN
			//         Closure NEVER Bypassed!)
			// =====================================================================
			{
				const double kNaN = std::numeric_limits<double>::quiet_NaN();
				const int lumaW = 64, lumaH = 64;
				const int cW = lumaW / 2, cH = lumaH / 2;
				const int dW422 = lumaW / 2, dH422 = lumaH;
				const ActiveRect active{ 0, 4, lumaW, 60 };

				TdV2Plane delivCb422(dW422, dH422, 0.0), delivCr422(dW422, dH422, 0.0);
				for (int y = 0; y < dH422; ++y)
				{
					for (int x = 0; x < dW422; ++x)
					{
						delivCb422.at(x, y) = static_cast<double>(static_cast<float>(500.0 + 30.0 * std::sin(2.0 * kPi * x / 15.0)));
						delivCr422.at(x, y) = static_cast<double>(static_cast<float>(520.0 - 25.0 * std::cos(2.0 * kPi * y / 19.0)));
					}
				}
				TdV2Plane delivR(lumaW, lumaH, 0.0), delivG(lumaW, lumaH, 0.0), delivB(lumaW, lumaH, 0.0);
				for (int y = 0; y < lumaH; ++y)
				{
					for (int x = 0; x < lumaW; ++x)
					{
						delivR.at(x, y) = static_cast<double>(static_cast<float>(430.0 + 25.0 * std::sin(2.0 * kPi * x / 23.0)));
						delivG.at(x, y) = static_cast<double>(static_cast<float>(470.0 + 20.0 * std::cos(2.0 * kPi * y / 29.0)));
						delivB.at(x, y) = static_cast<double>(static_cast<float>(510.0 - 18.0 * std::sin(2.0 * kPi * (x + y) / 31.0)));
					}
				}

				TdV2Plane activeDeltaCb(cW, cH, 0.0), activeDeltaCr(cW, cH, 0.0);
				for (int cy = 2; cy < 30; ++cy)
				{
					for (int cx = 0; cx < 16; ++cx)
					{
						activeDeltaCb.at(cx, cy) = +11.0;
						activeDeltaCr.at(cx, cy) = -9.0;
					}
				}
				const TdV2Plane zeroDeltaCb(cW, cH, 0.0);
				const TdV2Plane zeroDeltaCr(cW, cH, 0.0);

				GpuEngineGuard chGuard(ctx.gpu, MakePreset(Preset::Reference, Mode::On));

				// 1. Active YUV 4:2:0->4:2:2 call (allocates cached textures, dispatchCount == 1).
				ChromaGpuApplyInput yuvIn;
				yuvIn.lumaW = lumaW;
				yuvIn.lumaH = lumaH;
				yuvIn.deliveredFormat = DeliveredChromaFormat::Yuv422;
				yuvIn.codedSubsampling = ChromaSubsampling::Yuv420;
				yuvIn.siting = SitingSpec::Left();
				yuvIn.activeRect = active;
				yuvIn.deliveredCb = delivCb422;
				yuvIn.deliveredCr = delivCr422;
				yuvIn.codedDeltaCb = activeDeltaCb;
				yuvIn.codedDeltaCr = activeDeltaCr;

				const ChromaGpuApplyResult rYuvAct = chGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, yuvIn, nullptr);
				Assert::IsTrue(rYuvAct.succeeded, L"Cached YUV active call failed");
				Assert::AreEqual(1, rYuvAct.dispatchCount, L"Active YUV call must issue 1 dispatch");
				Assert::IsTrue(MaxAbsDiffRect(rYuvAct.outCb, delivCb422, ActiveRect{ 0, 4, 14, 60 }) > 5.0,
					L"Active YUV call must materially update Cb");

				// 2. All-zero finite YUV call -> MUST take 0-dispatch fast path with bit-exact passthrough!
				ChromaGpuApplyInput yuvZero = yuvIn;
				yuvZero.codedDeltaCb = zeroDeltaCb;
				yuvZero.codedDeltaCr = zeroDeltaCr;
				StandInRegistry siYuvZero;
				const ChromaGpuApplyResult rYuvZero = chGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, yuvZero, &siYuvZero);
				Assert::IsTrue(rYuvZero.succeeded, L"All-zero finite YUV fast path failed");
				Assert::AreEqual(0, rYuvZero.dispatchCount, L"All-zero finite YUV MUST issue 0 GPU dispatches");
				Assert::AreEqual(static_cast<size_t>(0u), rYuvZero.nonFinitePixels, L"All-zero finite YUV nonFinitePixels must be 0");
				Assert::IsFalse(siYuvZero.IsActive(StandInKind::NonFiniteClosure), L"All-zero finite YUV must NOT engage NonFiniteClosure");
				Assert::AreEqual(0, std::memcmp(rYuvZero.outCb.v.data(), delivCb422.v.data(), delivCb422.v.size() * sizeof(double)),
					L"All-zero finite YUV outCb must be bit-exact passthrough");
				Assert::AreEqual(0, std::memcmp(rYuvZero.outCr.v.data(), delivCr422.v.data(), delivCr422.v.size() * sizeof(double)),
					L"All-zero finite YUV outCr must be bit-exact passthrough");
				Assert::AreEqual(0.0, MaxAbsPlane(rYuvZero.deliveredDeltaCb, ActiveRect::Full(dW422, dH422)),
					L"All-zero finite YUV deliveredDeltaCb must be 0");

				// Naive buggy 0-dispatch fast path (checks ONLY codedDelta == 0, omitting delivered finiteness scan)
				// used as the behavioral Rule-3 negative control on the EXACT SAME yuvZeroNan & rgbZeroNan inputs!
				auto naiveUncheckedZeroSkip = [](const ChromaGpuApplyInput& in) -> ChromaGpuApplyResult
				{
					ChromaGpuApplyResult r;
					bool allZero = true;
					for (size_t i = 0; i < in.codedDeltaCb.v.size(); ++i)
					{
						if (!(in.codedDeltaCb.v[i] == 0.0) || !(in.codedDeltaCr.v[i] == 0.0))
						{
							allZero = false;
							break;
						}
					}
					if (allZero)
					{
						if (in.deliveredFormat == DeliveredChromaFormat::Rgb444)
						{
							r.outR = in.deliveredR;
							r.outG = in.deliveredG;
							r.outB = in.deliveredB;
						}
						else
						{
							r.outCb = in.deliveredCb;
							r.outCr = in.deliveredCr;
						}
						r.dispatchCount = 0;
						r.nonFinitePixels = 0;
						r.succeeded = true;
					}
					return r;
				};

				// 3. Immediately follow with all-zero coded delta + NaN deliveredCb -> MUST NOT skip dispatch!
				//    M-NEW-1 NaN closure MUST run on GPU (dispatchCount == 1, nonFinitePixels == 1, NonFiniteClosure active)!
				TdV2Plane nanDelivCb = delivCb422;
				nanDelivCb.at(8, 12) = kNaN;

				ChromaGpuApplyInput yuvZeroNan = yuvZero;
				yuvZeroNan.deliveredCb = nanDelivCb;

				// NEGATIVE CONTROL (Rule 3): Naive 0-dispatch bypass on the exact same yuvZeroNan leaks NaN & reports 0 closures!
				const ChromaGpuApplyResult naiveYuvNan = naiveUncheckedZeroSkip(yuvZeroNan);
				Assert::IsTrue(naiveYuvNan.succeeded && naiveYuvNan.dispatchCount == 0 && naiveYuvNan.nonFinitePixels == 0u,
					L"Negative control: naive unchecked YUV skip must bypass GPU dispatch and miss closure");
				Assert::IsFalse(std::isfinite(naiveYuvNan.outCb.at(8, 12)),
					L"Negative control: naive unchecked YUV 0-dispatch skip must leak NaN into outCb");

				StandInRegistry siYuvZeroNan;
				const ChromaGpuApplyResult rYuvZeroNan = chGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, yuvZeroNan, &siYuvZeroNan);
				Assert::IsTrue(rYuvZeroNan.succeeded, L"All-zero YUV + NaN deliveredCb must complete cleanly");
				Assert::AreEqual(1, rYuvZeroNan.dispatchCount,
					L"All-zero YUV + NaN deliveredCb MUST dispatch on GPU (dispatchCount == 1, never bypassed!)");
				AssertAllFinitePlane(rYuvZeroNan.outCb, L"All-zero YUV + NaN outCb must be 100% finite");
				AssertAllFinitePlane(rYuvZeroNan.outCr, L"All-zero YUV + NaN outCr must be 100% finite");
				Assert::AreEqual(0.0, rYuvZeroNan.outCb.at(8, 12), L"All-zero YUV + NaN deliveredCb must close to 0.0");
				Assert::AreEqual(static_cast<size_t>(1u), rYuvZeroNan.nonFinitePixels,
					L"All-zero YUV + NaN deliveredCb must report nonFinitePixels == 1");
				Assert::IsTrue(siYuvZeroNan.IsActive(StandInKind::NonFiniteClosure),
					L"All-zero YUV + NaN deliveredCb must engage NonFiniteClosure");

				// 4. Active RGB 4:2:0->4:4:4 call on same engine (reuses cached codedDelta + allocates cached RGB textures).
				ChromaGpuApplyInput rgbIn;
				rgbIn.lumaW = lumaW;
				rgbIn.lumaH = lumaH;
				rgbIn.deliveredFormat = DeliveredChromaFormat::Rgb444;
				rgbIn.codedSubsampling = ChromaSubsampling::Yuv420;
				rgbIn.siting = SitingSpec::Left();
				rgbIn.activeRect = active;
				rgbIn.matrix = YCbCrMatrixSpec::Bt709();
				rgbIn.deliveredR = delivR;
				rgbIn.deliveredG = delivG;
				rgbIn.deliveredB = delivB;
				rgbIn.codedDeltaCb = activeDeltaCb;
				rgbIn.codedDeltaCr = activeDeltaCr;

				const ChromaGpuApplyResult rRgbAct = chGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbIn, nullptr);
				Assert::IsTrue(rRgbAct.succeeded, L"Cached RGB active call failed");
				Assert::AreEqual(1, rRgbAct.dispatchCount, L"Active RGB call must issue 1 dispatch");
				Assert::IsTrue(MaxAbsDiffRect(rRgbAct.outR, delivR, ActiveRect{ 0, 4, 28, 60 }) > 5.0,
					L"Active RGB call must materially update R");

				// 5. All-zero finite RGB call -> MUST take 0-dispatch fast path with bit-exact passthrough!
				ChromaGpuApplyInput rgbZero = rgbIn;
				rgbZero.codedDeltaCb = zeroDeltaCb;
				rgbZero.codedDeltaCr = zeroDeltaCr;
				StandInRegistry siRgbZero;
				const ChromaGpuApplyResult rRgbZero = chGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbZero, &siRgbZero);
				Assert::IsTrue(rRgbZero.succeeded, L"All-zero finite RGB fast path failed");
				Assert::AreEqual(0, rRgbZero.dispatchCount, L"All-zero finite RGB MUST issue 0 GPU dispatches");
				Assert::AreEqual(static_cast<size_t>(0u), rRgbZero.nonFinitePixels, L"All-zero finite RGB nonFinitePixels must be 0");
				Assert::IsFalse(siRgbZero.IsActive(StandInKind::NonFiniteClosure), L"All-zero finite RGB must NOT engage NonFiniteClosure");
				Assert::AreEqual(0, std::memcmp(rRgbZero.outR.v.data(), delivR.v.data(), delivR.v.size() * sizeof(double)),
					L"All-zero finite RGB outR must be bit-exact passthrough");
				Assert::AreEqual(0, std::memcmp(rRgbZero.outG.v.data(), delivG.v.data(), delivG.v.size() * sizeof(double)),
					L"All-zero finite RGB outG must be bit-exact passthrough");
				Assert::AreEqual(0, std::memcmp(rRgbZero.outB.v.data(), delivB.v.data(), delivB.v.size() * sizeof(double)),
					L"All-zero finite RGB outB must be bit-exact passthrough");

				// 6. Immediately follow with all-zero coded delta + NaN deliveredR -> MUST NOT bypass M-NEW-1!
				TdV2Plane nanDelivR = delivR;
				nanDelivR.at(12, 16) = kNaN;

				ChromaGpuApplyInput rgbZeroNan = rgbZero;
				rgbZeroNan.deliveredR = nanDelivR;

				// NEGATIVE CONTROL (Rule 3): Naive 0-dispatch bypass on the exact same rgbZeroNan leaks NaN & reports 0 closures!
				const ChromaGpuApplyResult naiveRgbNan = naiveUncheckedZeroSkip(rgbZeroNan);
				Assert::IsTrue(naiveRgbNan.succeeded && naiveRgbNan.dispatchCount == 0 && naiveRgbNan.nonFinitePixels == 0u,
					L"Negative control: naive unchecked RGB skip must bypass GPU dispatch and miss closure");
				Assert::IsFalse(std::isfinite(naiveRgbNan.outR.at(12, 16)),
					L"Negative control: naive unchecked RGB 0-dispatch skip must leak NaN into outR");
				StandInRegistry siRgbZeroNan;
				const ChromaGpuApplyResult rRgbZeroNan = chGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbZeroNan, &siRgbZeroNan);
				Assert::IsTrue(rRgbZeroNan.succeeded, L"All-zero RGB + NaN deliveredR must complete cleanly");
				Assert::AreEqual(1, rRgbZeroNan.dispatchCount,
					L"All-zero RGB + NaN deliveredR MUST dispatch on GPU (dispatchCount == 1, M-NEW-1 never bypassed!)");
				AssertAllFinitePlane(rRgbZeroNan.outR, L"All-zero RGB + NaN outR must be 100% finite");
				AssertAllFinitePlane(rRgbZeroNan.outG, L"All-zero RGB + NaN outG must be 100% finite");
				AssertAllFinitePlane(rRgbZeroNan.outB, L"All-zero RGB + NaN outB must be 100% finite");
				Assert::AreEqual(0.0, rRgbZeroNan.outR.at(12, 16), L"All-zero RGB + NaN deliveredR must close to 0.0");
				Assert::AreEqual(delivG.at(12, 16), rRgbZeroNan.outG.at(12, 16), 1e-5, L"All-zero RGB + NaN finite G must be preserved");
				Assert::AreEqual(delivB.at(12, 16), rRgbZeroNan.outB.at(12, 16), 1e-5, L"All-zero RGB + NaN finite B must be preserved");
				Assert::AreEqual(static_cast<size_t>(1u), rRgbZeroNan.nonFinitePixels,
					L"All-zero RGB + NaN deliveredR must report nonFinitePixels == 1");
				Assert::IsTrue(siRgbZeroNan.IsActive(StandInKind::NonFiniteClosure),
					L"All-zero RGB + NaN deliveredR must engage NonFiniteClosure");

				// 7. Geometry change (32x32 YUV then back to 64x64 RGB) on same cached engine succeeds cleanly!
				{
					ChromaGpuApplyInput smallYuv;
					smallYuv.lumaW = 32;
					smallYuv.lumaH = 32;
					smallYuv.deliveredFormat = DeliveredChromaFormat::Yuv420;
					smallYuv.codedSubsampling = ChromaSubsampling::Yuv420;
					smallYuv.siting = SitingSpec::Left();
					smallYuv.activeRect = ActiveRect::Full(32, 32);
					smallYuv.deliveredCb = TdV2Plane(16, 16, 512.0);
					smallYuv.deliveredCr = TdV2Plane(16, 16, 512.0);
					smallYuv.codedDeltaCb = TdV2Plane(16, 16, 6.0);
					smallYuv.codedDeltaCr = TdV2Plane(16, 16, -4.0);

					const ChromaGpuApplyResult rSmall = chGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, smallYuv, nullptr);
					Assert::IsTrue(rSmall.succeeded && rSmall.dispatchCount == 1, L"Cached chroma resize 64->32 failed");
					Assert::AreEqual(518.0, rSmall.outCb.at(8, 8), 1e-4, L"Cached chroma 32x32 outCb mismatch");
					Assert::AreEqual(508.0, rSmall.outCr.at(8, 8), 1e-4, L"Cached chroma 32x32 outCr mismatch");

					const ChromaGpuApplyResult rBackRgb = chGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbIn, nullptr);
					Assert::IsTrue(rBackRgb.succeeded && rBackRgb.dispatchCount == 1, L"Cached chroma resize 32->64 RGB failed");
					Assert::IsTrue(MaxAbsDiffFull(rBackRgb.outR, rRgbAct.outR) <= 1e-5,
						L"Cached chroma resize back to 64x64 RGB must reproduce identical output");
				}
			}
			ctx.AssertCleanLog("ProcessFrameGpuZeroCopyAndCachedChromaReuseMatchCpuWrapper");
		}

		// =========================================================================
		// 9. GPU Subtle Non-Rigid Face / Eyelid-Lip Micro-Motion Matches CPU Without
		//    Wax Smearing on Both Preset::Reference and Preset::RealTime
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuSubtleFaceMicroMotionMatchesCpuWithoutWaxSmearing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuSubtleFaceMicroMotionMatchesCpuWithoutWaxSmearing)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			const int w = 64;
			const int h = 64;
			const int cw = w / 16;
			const int ch = h / 16;
			const ActiveRect full = ActiveRect::Full(w, h);

			// Realistic 10-bit portrait skin patch + crisp eyelid/lip crease + highlight localized inside Still cell (2, 2).
			// Shifted by +2.0 px in current frame relative to prevPeak & nextPeak while 16x16 ME reports vx=vy=0 (Still).
			auto renderPortrait = [&](double eyelidShiftY) -> TdV2Plane
			{
				TdV2Plane p(w, h, 0.0);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double dx = static_cast<double>(x) - 32.0;
						const double dy = static_cast<double>(y) - 32.0;
						const double shading = 470.0 + 42.0 * std::cos(2.0 * kPi * dx / 96.0) * std::cos(2.0 * kPi * dy / 88.0);
						const double skinTex = 9.0 * std::sin(2.0 * kPi * (x / 7.3 + y / 9.1) + 0.3)
						                     + 7.0 * std::cos(2.0 * kPi * (x / 5.1 - y / 6.7) + 1.4);
						double val = shading + skinTex;

						if (x >= 34 && x < 46)
						{
							const double cx = static_cast<double>(x) - 39.5;
							const double arch = 0.04 * cx * cx;
							const double centerY = 39.0 + eyelidShiftY + arch;
							const double distCrease = static_cast<double>(y) - centerY;
							const double distHighlight = static_cast<double>(y) - (centerY - 1.6);
							const double horizTaper = std::exp(-0.5 * (cx / 4.2) * (cx / 4.2));
							val -= 175.0 * horizTaper * std::exp(-0.5 * (distCrease / 0.75) * (distCrease / 0.75));
							val +=  65.0 * horizTaper * std::exp(-0.5 * (distHighlight / 0.75) * (distHighlight / 0.75));
						}
						p.at(x, y) = val;
					}
				}
				return p;
			};

			const TdV2Plane refMaster = renderPortrait(0.0);
			const TdV2Plane curMaster = renderPortrait(2.0); // +2.0 px eyelid/lip micro-shift!

			const TdV2Plane curReceived = AddCodingDamage(curMaster, 7.0, 1201u, 0.15, full);
			const TdV2Plane prevPeak    = AddCodingDamage(refMaster, 1.2, 1202u, 0.0, full);
			const TdV2Plane nextPeak    = AddCodingDamage(refMaster, 1.2, 1203u, 0.0, full);

			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			const ActiveRect microRect{ 34, 37, 46, 45 };
			const ActiveRect skinRect{ 2, 2, 30, 30 };
			const double curSkinRmse = std::sqrt(PlaneMse(curReceived, curMaster, skinRect));

			// Reserve a compact RealTime ScratchArena to exercise the full RealTime GPU path too.
			const std::vector<VpSkeleton::ArenaRequest> rtReqs = TdV2GpuEngine::ArenaRequests(ctx.gpu, w, h, 16, Preset::RealTime);
			const VpSkeleton::ArenaPlan rtPlan = VpSkeleton::PlanArena(rtReqs, VpSkeleton::Tier::T1);
			VpSkeleton::PlTexBackend texBackend(ctx.gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> rtArena(texBackend);
			Assert::IsTrue(rtArena.Reserve(rtPlan), L"ScratchArena::Reserve(RealTime) for portrait test failed");

			struct FaceModeCase
			{
				bool transform8x8;
				ResidualMode resMode;
				const char* tag;
			};
			const FaceModeCase modeCases[2] = {
				{ false, ResidualMode::Cell,   "GpuFace-UnknownCELL" },
				{ true,  ResidualMode::Strict, "GpuFace-8x8STRICT"   }
			};

			for (const FaceModeCase& mc : modeCases)
			{
				FrameProcessInput in;
				in.seq = mc.transform8x8 ? 902 : 901;
				in.receivedY = curReceived;
				in.hasCleanSplit = true;
				in.cleanY = curReceived;
				in.activeRect = full;
				in.prevPeak = { &prevPeak, &stillMf, false };
				in.nextPeak = { &nextPeak, &stillMf, false };
				in.hasStepPrior = true;
				in.estimatedStepDelta = 12.0;
				in.deadZonePhi = kDeadZonePhiInter;
				in.zeroCoeffFraction = 0.35;
				in.transformIdentified8x8 = mc.transform8x8;

				// Pass-1 face mask (plan Q2 / s1.3 L127 / s3.3: moving face delta hash == 0):
				// Mask cell (2, 2) containing the moving eyelid/lip crease!
				std::vector<uint8_t> faceMask(static_cast<size_t>(cw) * static_cast<size_t>(ch), 0u);
				faceMask[2u * static_cast<size_t>(cw) + 2u] = 1u;
				in.faceMask = &faceMask;

				// 1. CPU Reference Engine with Pass-1 face mask
				Config cfgRef = MakePreset(Preset::Reference, Mode::On);
				cfgRef.residualMode = mc.resMode;
				cfgRef.cellProjIterations = 2;
				cfgRef.enableLongAnchor = false;
				TdV2ReferenceEngine cpuEng(cfgRef);
				StandInRegistry cpuFaceSi;
				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuFaceSi);
				Assert::IsTrue(cpuFaceSi.IsActive(StandInKind::FaceNonRigidMask),
					L"CPU Pass-1 faceMask must engage StandInKind::FaceNonRigidMask");

				// 2. GPU Preset::Reference -> MUST match CPU within <= 1e-3 10-bit code!
				GpuEngineGuard gpuRefGuard(ctx.gpu, cfgRef);
				StandInRegistry gpuRefSi;
				const GpuProcessResult gpuRefRes = gpuRefGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuRefSi);
				AssertCpuGpuFrameParity(cpuRes, gpuRefRes, curReceived, curReceived, full, mc.tag);
				Assert::IsTrue(gpuRefSi.IsActive(StandInKind::FaceNonRigidMask),
					L"GPU Reference Pass-1 faceMask must engage StandInKind::FaceNonRigidMask");

				// 3. GPU Preset::RealTime (compact FP32 band path on ScratchArena)
				Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
				cfgRt.residualMode = mc.resMode;
				cfgRt.cellProjIterations = 2;
				cfgRt.enableLongAnchor = false;
				GpuEngineGuard gpuRtGuard(ctx.gpu, cfgRt);
				StandInRegistry gpuRtSi;
				rtArena.BeginFrame();
				const GpuProcessResult gpuRtRes = gpuRtGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, &rtArena, &gpuRtSi);
				Assert::IsTrue(gpuRtRes.succeeded && !gpuRtRes.scratchShort,
					FormatTagMsg(mc.tag, "GPU RealTime portrait ProcessFrame failed").c_str());
				AssertAllFinitePlane(gpuRtRes.outputY, L"GPU RealTime portrait outputY must be finite");
				Assert::IsTrue(gpuRtSi.IsActive(StandInKind::FaceNonRigidMask),
					L"GPU RealTime Pass-1 faceMask must engage StandInKind::FaceNonRigidMask");

				// Verify BOTH GPU Reference and GPU RealTime enforce exact delta == 0 on masked moving face cell (2,2)
				// (plan s3.3: "moving face delta hash = 0", zero extra harm) while still repairing unmasked background!
				TdV2Plane curReceivedF32(w, h, 0.0);
				for (size_t i = 0; i < curReceived.v.size(); ++i)
					curReceivedF32.v[i] = static_cast<double>(static_cast<float>(curReceived.v[i]));
				const double curMicroRmseF32 = std::sqrt(PlaneMse(curReceivedF32, curMaster, microRect));
				const ActiveRect faceCellRect{ 32, 32, 48, 48 };
				auto verifyPass1FaceProtected = [&](const GpuProcessResult& r, const char* presetTag)
				{
					Assert::AreEqual(0.0, MaxAbsPlane(r.tdDelta, faceCellRect),
						FormatTagMsg(presetTag, "Masked face cell tdDelta must be exact 0.0").c_str());
					Assert::AreEqual(0.0, MaxAbsDiffRect(r.outputY, curReceivedF32, faceCellRect),
						FormatTagMsg(presetTag, "Masked face cell outputY must equal R32F receivedY bit-exact").c_str());
					const double tdMicroRmse = std::sqrt(PlaneMse(r.outputY, curMaster, microRect));
					const double tdSkinRmse  = std::sqrt(PlaneMse(r.outputY, curMaster, skinRect));
					Assert::AreEqual(curMicroRmseF32, tdMicroRmse, 1e-12,
						FormatTagMsg(presetTag, "Masked face micro-RMSE=%.6f != R32F received=%.6f", tdMicroRmse, curMicroRmseF32).c_str());
					Assert::IsTrue(tdSkinRmse < curSkinRmse * 0.88,
						FormatTagMsg(presetTag, "Unmasked background skin not strongly repaired (td=%.2f >= 0.88*cur=%.2f)",
							tdSkinRmse, curSkinRmse * 0.88).c_str());
				};

				verifyPass1FaceProtected(gpuRefRes, mc.transform8x8 ? "GpuRef-8x8STRICT" : "GpuRef-UnknownCELL");
				verifyPass1FaceProtected(gpuRtRes,  mc.transform8x8 ? "GpuRT-8x8STRICT"  : "GpuRT-UnknownCELL");

				// NEGATIVE CONTROL (Unmasked run on exact same portrait): removing faceMask produces non-zero delta
				// inside faceCellRect, proving faceMask is actively suppressing temporal blending on the moving face!
				FrameProcessInput unmaskedIn = in;
				unmaskedIn.faceMask = nullptr;
				StandInRegistry unmaskedSi;
				const GpuProcessResult unmaskedRes = gpuRefGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, unmaskedIn, nullptr, &unmaskedSi);
				Assert::IsTrue(unmaskedRes.succeeded, L"Unmasked negative control failed");
				Assert::IsFalse(unmaskedSi.IsActive(StandInKind::FaceNonRigidMask),
					L"Negative control: unmasked run must NOT engage FaceNonRigidMask");
				Assert::IsTrue(MaxAbsPlane(unmaskedRes.tdDelta, faceCellRect) > 1.0,
					L"Negative control: unmasked portrait run must produce non-zero delta (> 1.0) on face cell");
			}

			// ---- Part B (H13b / Full-Diff HIGH-2): GPU Unmasked Subtle Cell-Boundary Micro-Motion
			//      enablePerCornerHuber = true vs enablePerCornerHuber = false on BOTH Reference & RealTime! ----
			{
				auto renderFold = [&](double foldShiftY) -> TdV2Plane
				{
					TdV2Plane p(w, h, 0.0);
					for (int y = 0; y < h; ++y)
					{
						for (int x = 0; x < w; ++x)
						{
							const double dx = static_cast<double>(x) - 32.0;
							const double dy = static_cast<double>(y) - 32.0;
							const double shading = 470.0 + 42.0 * std::cos(2.0 * kPi * dx / 96.0) * std::cos(2.0 * kPi * dy / 88.0);
							const double tex = 9.0 * std::sin(2.0 * kPi * (x / 7.3 + y / 9.1) + 0.3)
							                 + 7.0 * std::cos(2.0 * kPi * (x / 5.1 - y / 6.7) + 1.4);
							double val = shading + tex;
							// Subtle unmasked non-face fold localized right at the left boundary of cell (2, 2): x in [32, 42).
							if (x >= 32 && x < 42)
							{
								const double cx = static_cast<double>(x) - 36.5;
								const double centerY = 37.0 + foldShiftY;
								const double dist = static_cast<double>(y) - centerY;
								const double horizTaper = std::exp(-0.5 * (cx / 3.2) * (cx / 3.2));
								val -= 140.0 * horizTaper * std::exp(-0.5 * (dist / 0.75) * (dist / 0.75));
								val +=  50.0 * horizTaper * std::exp(-0.5 * ((dist + 1.6) / 0.75) * ((dist + 1.6) / 0.75));
							}
							p.at(x, y) = val;
						}
					}
					return p;
				};

				const TdV2Plane fRefMaster = renderFold(0.0);
				const TdV2Plane fCurMaster = renderFold(2.0);
				const TdV2Plane fCurRec    = AddCodingDamage(fCurMaster, 7.0, 1251u, 0.0, full);
				const TdV2Plane fPrevPeak  = AddCodingDamage(fRefMaster, 1.2, 1252u, 0.0, full);
				const TdV2Plane fNextPeak  = AddCodingDamage(fRefMaster, 1.2, 1253u, 0.0, full);

				const ActiveRect microCellRect{ 32, 32, 48, 48 };
				const ActiveRect bgRect{ 2, 2, 30, 30 };
				const double curFoldMicroRmse = std::sqrt(PlaneMse(fCurRec, fCurMaster, microCellRect));
				const double curFoldBgRmse    = std::sqrt(PlaneMse(fCurRec, fCurMaster, bgRect));

				FrameProcessInput hIn;
				hIn.seq = 950;
				hIn.receivedY = fCurRec;
				hIn.hasCleanSplit = true;
				hIn.cleanY = fCurRec;
				hIn.activeRect = full;
				hIn.prevPeak = { &fPrevPeak, &stillMf, false };
				hIn.nextPeak = { &fNextPeak, &stillMf, false };
				hIn.hasStepPrior = true;
				hIn.estimatedStepDelta = 20.0;
				hIn.deadZonePhi = kDeadZonePhiInter;
				hIn.zeroCoeffFraction = 0.20;
				hIn.faceMask = nullptr; // Explicitly UNMASKED non-face subtle micro-motion!

				// 1. Preset::Reference: GPU == CPU <= 1e-3 for BOTH enablePerCornerHuber = true AND false!
				Config cfgRefOn = MakePreset(Preset::Reference, Mode::On);
				cfgRefOn.enableLongAnchor = false;
				cfgRefOn.enablePerCornerHuber = true;
				cfgRefOn.pixelBoundKappa = 3.0;
				cfgRefOn.enableJointCrossBandBound = false;
				cfgRefOn.enableA2eEmpiricalPrior = false;
				cfgRefOn.enableEmpiricalBayesShrinkage = false;
				cfgRefOn.enableBandDependentPool = false;
				cfgRefOn.solverMode = SolverMode::LegacyClipRescale;
				cfgRefOn.enableSmoothWarpVectors = false;
				cfgRefOn.enableHardFbOcclusionGate = false;
				cfgRefOn.enableSmoothLayer4Guard = false;
				Config cfgRefOff = cfgRefOn;
				cfgRefOff.enablePerCornerHuber = false;

				TdV2ReferenceEngine cpuRefOnEng(cfgRefOn), cpuRefOffEng(cfgRefOff);
				GpuEngineGuard gpuRefOnGuard(ctx.gpu, cfgRefOn), gpuRefOffGuard(ctx.gpu, cfgRefOff);
				const FrameProcessResult cRefOn  = cpuRefOnEng.ProcessFrame(hIn, nullptr);
				const FrameProcessResult cRefOff = cpuRefOffEng.ProcessFrame(hIn, nullptr);
				const GpuProcessResult   gRefOn  = gpuRefOnGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, hIn, nullptr, nullptr);
				const GpuProcessResult   gRefOff = gpuRefOffGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, hIn, nullptr, nullptr);
				AssertCpuGpuFrameParity(cRefOn,  gRefOn,  fCurRec, fCurRec, full, "H13b-RefHuberON");
				AssertCpuGpuFrameParity(cRefOff, gRefOff, fCurRec, fCurRec, full, "H13b-RefHuberOFF");

				const double gRefOnMicro  = std::sqrt(PlaneMse(gRefOn.outputY,  fCurMaster, microCellRect));
				const double gRefOffMicro = std::sqrt(PlaneMse(gRefOff.outputY, fCurMaster, microCellRect));
				const double gRefOnBg     = std::sqrt(PlaneMse(gRefOn.outputY,  fCurMaster, bgRect));
				Assert::IsTrue(gRefOnMicro <= curFoldMicroRmse,
					FormatMsg("H13b GPU Reference Huber-ON violated strict no-harm (%.3f > %.3f)", gRefOnMicro, curFoldMicroRmse).c_str());
				Assert::IsTrue(gRefOffMicro > gRefOnMicro && gRefOffMicro > curFoldMicroRmse,
					FormatMsg("H13b GPU Reference negative control: Huber-OFF (%.3f) must degrade vs Huber-ON (%.3f) and violate no-harm",
						gRefOffMicro, gRefOnMicro).c_str());
				Assert::IsTrue(gRefOnBg < curFoldBgRmse * 0.88,
					FormatMsg("H13b GPU Reference Huber-ON failed to repair stationary bg (%.2f >= %.2f)",
						gRefOnBg, curFoldBgRmse * 0.88).c_str());

				// 2. Preset::RealTime (poolR = 0): GPU Huber-ON satisfies strict no-harm while GPU Huber-OFF degrades!
				Config cfgRtOn = MakePreset(Preset::RealTime, Mode::On);
				cfgRtOn.enableLongAnchor = false;
				cfgRtOn.enablePerCornerHuber = true;
				cfgRtOn.pixelBoundKappa = 3.0;
				cfgRtOn.enableJointCrossBandBound = false;
				cfgRtOn.enableA2eEmpiricalPrior = false;
				cfgRtOn.enableEmpiricalBayesShrinkage = false;
				cfgRtOn.enableBandDependentPool = false;
				cfgRtOn.solverMode = SolverMode::LegacyClipRescale;
				cfgRtOn.enableSmoothWarpVectors = false;
				cfgRtOn.enableHardFbOcclusionGate = false;
				cfgRtOn.enableSmoothLayer4Guard = false;
				Config cfgRtOff = cfgRtOn;
				cfgRtOff.enablePerCornerHuber = false;

				GpuEngineGuard gpuRtOnGuard(ctx.gpu, cfgRtOn), gpuRtOffGuard(ctx.gpu, cfgRtOff);
				rtArena.BeginFrame();
				const GpuProcessResult gRtOn  = gpuRtOnGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, hIn, &rtArena, nullptr);
				rtArena.BeginFrame();
				const GpuProcessResult gRtOff = gpuRtOffGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, hIn, &rtArena, nullptr);
				Assert::IsTrue(gRtOn.succeeded && !gRtOn.scratchShort, L"H13b GPU RealTime Huber-ON failed");
				Assert::IsTrue(gRtOff.succeeded && !gRtOff.scratchShort, L"H13b GPU RealTime Huber-OFF failed");

				const double gRtOnMicro  = std::sqrt(PlaneMse(gRtOn.outputY,  fCurMaster, microCellRect));
				const double gRtOffMicro = std::sqrt(PlaneMse(gRtOff.outputY, fCurMaster, microCellRect));
				const double gRtOnBg     = std::sqrt(PlaneMse(gRtOn.outputY,  fCurMaster, bgRect));
				Assert::IsTrue(gRtOnMicro <= curFoldMicroRmse,
					FormatMsg("H13b GPU RealTime Huber-ON violated strict no-harm (%.3f > %.3f)", gRtOnMicro, curFoldMicroRmse).c_str());
				Assert::IsTrue(gRtOffMicro > gRtOnMicro && gRtOffMicro > curFoldMicroRmse,
					FormatMsg("H13b GPU RealTime negative control: Huber-OFF (%.3f) must worsen vs Huber-ON (%.3f)",
						gRtOffMicro, gRtOnMicro).c_str());
				Assert::IsTrue(gRtOnBg < curFoldBgRmse * 0.88,
					FormatMsg("H13b GPU RealTime Huber-ON failed to repair stationary bg (%.2f >= %.2f)",
						gRtOnBg, curFoldBgRmse * 0.88).c_str());
			}
			Assert::AreEqual(static_cast<uint64_t>(0u), rtArena.NestedScopes(),
				L"Portrait RealTime ScratchArena must finish with NestedScopes == 0");
			ctx.AssertCleanLog("GpuSubtleFaceMicroMotionMatchesCpuWithoutWaxSmearing");
		}

		// =========================================================================
		// 10. H5: Prepacked motionVecTex/motionMetaTex Fixed Slots (prev=0, next=1,
		//     carry=2) With prevPeak == nullptr + Texture Dimension Mismatch Guards
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(PrepackedMotionFixedSlotsPrevNullAndTextureDimensionGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PrepackedMotionFixedSlotsPrevNullAndTextureDimensionGuards)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			struct OwnedTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit OwnedTex(pl_gpu g) : gpu(g) {}
				~OwnedTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				OwnedTex(const OwnedTex&) = delete;
				OwnedTex& operator=(const OwnedTex&) = delete;
			};

			const int w = 64, h = 64;
			const int cw = w / 16, ch = h / 16;
			const ActiveRect full = ActiveRect::Full(w, h);
			const double dx = 2.0, dy = 1.0;

			const pl_fmt fmtR32    = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32   = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtR32); Assert::IsNotNull(fmtRG32); Assert::IsNotNull(fmtRGBA32);

			// Frame 0 (seed carry): t = 0; Frame 1 (cur): t = 1 (+dx, +dy); Next peak: t = 2 (+2*dx, +2*dy).
			// True motion from cur(t=1) to:
			//   - slot 1 (nextPeak, t=2):  (+2.0, +1.0)
			//   - slot 2 (carry,    t=0):  (-2.0, -1.0)  <-- OPPOSITE direction to next!
			//   - slot 0 (prevPeak, NULL): poisoned garbage (+11.0, -9.0, valid=0)
			// High-contrast bandlimited 10-bit scene (strong M/H energy -> zero spurious focus veto)
			// paired with crisp I-frame carry seed (noise=0.5), noisy current valley (noise=8.0), and noisier next ref (noise=7.0)
			// so carry dominates true-slot fusion while wrong-slot carry warping diverges sharply (> 5.0 codes)!
			auto renderH5Scene = [&](double sx, double sy) -> TdV2Plane
			{
				TdV2Plane p(w, h, 0.0);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double gx = static_cast<double>(x) - sx;
						const double gy = static_cast<double>(y) - sy;
						p.at(x, y) = 512.0
							+ 120.0 * std::sin(2.0 * kPi * (gx / 11.0 + gy / 13.0))
							+  90.0 * std::cos(2.0 * kPi * (gx / 7.0  - gy / 9.0));
					}
				}
				return p;
			};
			const TdV2Plane m0 = renderH5Scene(0.0, 0.0);
			const TdV2Plane m1 = renderH5Scene(1.0 * dx, 1.0 * dy);
			const TdV2Plane m2 = renderH5Scene(2.0 * dx, 2.0 * dy);
			const TdV2Plane f0Clean = AddCodingDamage(m0, 0.5, 10001u, 0.0, full);
			const TdV2Plane f1Clean = AddCodingDamage(m1, 8.0, 10002u, 0.0, full);
			const TdV2Plane f2Clean = AddCodingDamage(m2, 7.0, 10003u, 0.0, full);

			const CellMotionField mfNext  = CellMotionField::Uniform(cw, ch, +dx, +dy, +dx, +dy, RegionMotionClass::Camera);
			const CellMotionField mfCarry = CellMotionField::Uniform(cw, ch, -dx, -dy, -dx, -dy, RegionMotionClass::Camera);

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = true;

			// 1. Ground-truth CPU reference: frame 0 seed -> frame 1 with prevPeak=nullptr, nextPeak=f2Clean, carry=f0Clean.
			TdV2ReferenceEngine cpuEng(cfg);
			{
				FrameProcessInput cIn0;
				cIn0.seq = 1000;
				cIn0.receivedY = f0Clean;
				cIn0.hasCleanSplit = true;
				cIn0.cleanY = f0Clean;
				cIn0.activeRect = full;
				cpuEng.ProcessFrame(cIn0, nullptr);
				Assert::IsTrue(cpuEng.HasCarry(), L"CPU frame 0 must seed carry");
			}
			FrameProcessInput cIn1;
			cIn1.seq = 1001;
			cIn1.receivedY = f1Clean;
			cIn1.hasCleanSplit = true;
			cIn1.cleanY = f1Clean;
			cIn1.activeRect = full;
			cIn1.prevPeak = { nullptr, nullptr, false }; // prevPeak strictly NULL!
			cIn1.nextPeak = { &f2Clean, &mfNext, false };
			cIn1.carryMotion = mfCarry;
			cIn1.hasCarryMotion = true;
			cIn1.hasStepPrior = true;
			cIn1.estimatedStepDelta = 24.0;
			cIn1.deadZonePhi = kDeadZonePhiInter;
			cIn1.zeroCoeffFraction = 0.35;
			const FrameProcessResult cpuRes1 = cpuEng.ProcessFrame(cIn1, nullptr);
			Assert::IsTrue(cpuRes1.carryUsed && cpuRes1.activeRefCount == 2u,
				L"CPU frame 1 must fuse 2 refs (next + carry) with prevPeak == nullptr");
			Assert::AreEqual(static_cast<size_t>(0u), cpuRes1.focusVetoCells,
				L"H5 high-contrast scene must have zero spurious focus veto cells");

			// 2. Zero-copy GPU ProcessFrameGpu with prepacked motionVecTex/motionMetaTex/cellPriorTex and prevPeak == nullptr!
			OwnedTex recTex(ctx.gpu), nextTex(ctx.gpu), outYTex(ctx.gpu), outCleanTex(ctx.gpu), outDeltaTex(ctx.gpu);
			OwnedTex motVecTex(ctx.gpu), motMetaTex(ctx.gpu), priorTex(ctx.gpu);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, recTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, nextTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCleanTex.tex, w, h, fmtR32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDeltaTex.tex, w, h, fmtRG32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, motVecTex.tex, 3 * cw, ch, fmtRGBA32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, motMetaTex.tex, 3 * cw, ch, fmtRG32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, priorTex.tex, cw, ch, fmtRG32, true, false, true, false));

			// Pack fixed slots: slot 0 = prev (poisoned), slot 1 = next (+dx, +dy), slot 2 = carry (-dx, -dy).
			std::vector<float> vecBuf(static_cast<size_t>(3 * cw * ch) * 4u, 0.0f);
			std::vector<float> metaBuf(static_cast<size_t>(3 * cw * ch) * 2u, 0.0f);
			auto writeSlot = [&](int slot, float vx, float vy, float cls, float valid)
			{
				for (int cy = 0; cy < ch; ++cy)
				{
					for (int cx = 0; cx < cw; ++cx)
					{
						const size_t t = static_cast<size_t>(cy) * static_cast<size_t>(3 * cw) + static_cast<size_t>(slot * cw + cx);
						vecBuf[t * 4u + 0u] = vx;
						vecBuf[t * 4u + 1u] = vy;
						vecBuf[t * 4u + 2u] = vx;
						vecBuf[t * 4u + 3u] = vy;
						metaBuf[t * 2u + 0u] = cls;
						metaBuf[t * 2u + 1u] = valid;
					}
				}
			};
			writeSlot(0, +11.0f, -9.0f, static_cast<float>(RegionMotionClass::Camera), 0.0f);
			writeSlot(1, static_cast<float>(+dx), static_cast<float>(+dy), static_cast<float>(RegionMotionClass::Camera), 1.0f);
			writeSlot(2, static_cast<float>(-dx), static_cast<float>(-dy), static_cast<float>(RegionMotionClass::Camera), 1.0f);
			Assert::IsTrue(Detail::UploadFloats(ctx.gpu, motVecTex.tex, vecBuf.data()));
			Assert::IsTrue(Detail::UploadFloats(ctx.gpu, motMetaTex.tex, metaBuf.data()));
			std::vector<float> priorBuf(static_cast<size_t>(cw * ch) * 2u, 0.0f);
			Assert::IsTrue(Detail::UploadFloats(ctx.gpu, priorTex.tex, priorBuf.data()));

			GpuEngineGuard zcGuard(ctx.gpu, cfg);
			// Seed carry on frame 0
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, f0Clean));
			{
				GpuFrameInput zIn0;
				zIn0.seq = 1000; zIn0.w = w; zIn0.h = h;
				zIn0.receivedYTex = recTex.tex;
				zIn0.cleanYTex = recTex.tex;
				zIn0.hasCleanSplit = true;
				zIn0.activeRect = full;
				GpuFrameOutput zOut0;
				zOut0.outputYTex = outYTex.tex;
				zOut0.outputCleanTex = outCleanTex.tex;
				Assert::IsTrue(zcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zIn0, zOut0, nullptr, nullptr),
					L"H5: zero-copy seed frame failed");
				Assert::IsTrue(zcGuard.engine.HasCarry(), L"H5: zero-copy seed must establish carry");
			}

			// Active frame 1 with prevPeak == nullptr, nextPeak != nullptr, carry active, prepacked fixed slots!
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, f1Clean));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, nextTex.tex, f2Clean));
			GpuFrameInput zIn1;
			zIn1.seq = 1001; zIn1.w = w; zIn1.h = h;
			zIn1.receivedYTex = recTex.tex;
			zIn1.cleanYTex = recTex.tex;
			zIn1.hasCleanSplit = true;
			zIn1.activeRect = full;
			zIn1.prevPeak = { nullptr, nullptr, false };
			zIn1.nextPeak = { nextTex.tex, nullptr, false };
			zIn1.motionVecTex = motVecTex.tex;
			zIn1.motionMetaTex = motMetaTex.tex;
			zIn1.cellPriorTex = priorTex.tex;
			zIn1.hasStepPrior = true;
			zIn1.estimatedStepDelta = 24.0;
			zIn1.deadZonePhi = kDeadZonePhiInter;
			zIn1.zeroCoeffFraction = 0.35;

			GpuFrameOutput zOut1;
			zOut1.outputYTex = outYTex.tex;
			zOut1.outputCleanTex = outCleanTex.tex;
			zOut1.tdDeltaTex = outDeltaTex.tex;
			zOut1.readbackCellDiagnostics = true;

			Assert::IsTrue(zcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zIn1, zOut1, nullptr, nullptr),
				L"H5: prepacked fixed-slot ProcessFrameGpu with prevPeak==nullptr failed");
			Assert::IsTrue(zOut1.succeeded && zOut1.carryUsed && zOut1.activeRefCount == 2u,
				L"H5: prepacked frame 1 must fuse 2 refs (next + carry)");

			TdV2Plane gpuOutY, gpuOutClean;
			Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outYTex.tex, w, h, gpuOutY));
			Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outCleanTex.tex, w, h, gpuOutClean));
			const double parityErrY = MaxAbsDiffFull(gpuOutY, cpuRes1.outputY);
			const double parityErrClean = MaxAbsDiffFull(gpuOutClean, cpuRes1.outputClean);
			Assert::IsTrue(parityErrY <= kGpuCpuParityTol,
				FormatMsg("H5: prepacked prevPeak=null outputY |GPU-CPU|=%.6f > 1e-3 (wrong motion slot?)", parityErrY).c_str());
			Assert::IsTrue(parityErrClean <= kGpuCpuParityTol,
				FormatMsg("H5: prepacked prevPeak=null outputClean |GPU-CPU|=%.6f > 1e-3", parityErrClean).c_str());

			// NEGATIVE CONTROL (Exact pre-fix H5 slot-compaction bug on the exact same frames!):
			// Warping carry with NEXT's vectors (+dx, +dy instead of -dx, -dy) diverges sharply from true output!
			{
				TdV2ReferenceEngine buggyEng(cfg);
				FrameProcessInput bIn0;
				bIn0.seq = 1000; bIn0.receivedY = f0Clean; bIn0.hasCleanSplit = true; bIn0.cleanY = f0Clean; bIn0.activeRect = full;
				buggyEng.ProcessFrame(bIn0, nullptr);
				FrameProcessInput bIn1 = cIn1;
				bIn1.carryMotion = mfNext; // WRONG: next's opposite-direction motion applied to carry!
				const FrameProcessResult buggyRes1 = buggyEng.ProcessFrame(bIn1, nullptr);
				const double slotBugDiff = MaxAbsDiffFull(buggyRes1.outputY, cpuRes1.outputY);
				const double trueRmse = std::sqrt(PlaneMse(gpuOutY, m1, full));
				const double buggyRmse = std::sqrt(PlaneMse(buggyRes1.outputY, m1, full));
				Assert::IsTrue(slotBugDiff > 5.0,
					FormatMsg("H5 negative control: wrong carry motion slot diff=%.3f <= 5.0 codes", slotBugDiff).c_str());
				Assert::IsTrue(buggyRmse > trueRmse + 0.5,
					FormatMsg("H5 negative control: wrong carry motion RMSE=%.3f not worse than true=%.3f", buggyRmse, trueRmse).c_str());
			}

			// 2b. Round-3 MEDIUM-1: Prepacked 3*cw motion + prevPeak==null + nextPeak!=null + prevPeak2!=null + active carry:
			//     prevPeak2 has NO fixed slot in 3*cw prepacked motion -> skips visibly (MotionFieldStandIn, motionStandInRefs>=1)
			//     while carry stays locked to fixed slot 2 (NEVER pushed onto poisoned slot 0!) matching CPU < 1e-3!
			{
				OwnedTex p2Tex(ctx.gpu), m1VecTex(ctx.gpu), m1MetaTex(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, p2Tex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, m1VecTex.tex, 3 * cw, ch, fmtRGBA32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, m1MetaTex.tex, 3 * cw, ch, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, p2Tex.tex, f0Clean));

				// Poison slot 0 with valid=1.0 and bogus (vx=12, vy=12) so any slot-0 hijack would severely corrupt output!
				std::vector<float> m1VecBuf(static_cast<size_t>(3 * cw * ch) * 4u, 0.0f);
				std::vector<float> m1MetaBuf(static_cast<size_t>(3 * cw * ch) * 2u, 0.0f);
				auto writeM1Slot = [&](int slot, float vx, float vy, float cls, float valid)
				{
					for (int cy = 0; cy < ch; ++cy)
					{
						for (int cx = 0; cx < cw; ++cx)
						{
							const size_t t = static_cast<size_t>(cy) * static_cast<size_t>(3 * cw) + static_cast<size_t>(slot * cw + cx);
							m1VecBuf[t * 4u + 0u] = vx;  m1VecBuf[t * 4u + 1u] = vy;
							m1VecBuf[t * 4u + 2u] = vx;  m1VecBuf[t * 4u + 3u] = vy;
							m1MetaBuf[t * 2u + 0u] = cls; m1MetaBuf[t * 2u + 1u] = valid;
						}
					}
				};
				writeM1Slot(0, +12.0f, +12.0f, static_cast<float>(RegionMotionClass::Camera), 1.0f);
				writeM1Slot(1, static_cast<float>(+dx), static_cast<float>(+dy), static_cast<float>(RegionMotionClass::Camera), 1.0f);
				writeM1Slot(2, static_cast<float>(-dx), static_cast<float>(-dy), static_cast<float>(RegionMotionClass::Camera), 1.0f);
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, m1VecTex.tex, m1VecBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, m1MetaTex.tex, m1MetaBuf.data()));

				GpuEngineGuard m1Guard(ctx.gpu, cfg);
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, f0Clean));
				{
					GpuFrameInput sIn0;
					sIn0.seq = 1000; sIn0.w = w; sIn0.h = h;
					sIn0.receivedYTex = recTex.tex; sIn0.cleanYTex = recTex.tex; sIn0.hasCleanSplit = true; sIn0.activeRect = full;
					GpuFrameOutput sOut0; sOut0.outputYTex = outYTex.tex; sOut0.outputCleanTex = outCleanTex.tex;
					Assert::IsTrue(m1Guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, sIn0, sOut0, nullptr, nullptr));
					Assert::IsTrue(m1Guard.engine.HasCarry());
				}

				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, f1Clean));
				GpuFrameInput m1In = zIn1;
				m1In.prevPeak  = { nullptr, nullptr, false };
				m1In.nextPeak  = { nextTex.tex, nullptr, false };
				m1In.prevPeak2 = { p2Tex.tex, nullptr, false };
				m1In.motionVecTex  = m1VecTex.tex;
				m1In.motionMetaTex = m1MetaTex.tex;

				GpuFrameOutput m1Out;
				m1Out.outputYTex = outYTex.tex;
				m1Out.outputCleanTex = outCleanTex.tex;
				m1Out.tdDeltaTex = outDeltaTex.tex;
				m1Out.readbackCellDiagnostics = true;

				StandInRegistry m1Si;
				Assert::IsTrue(m1Guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, m1In, m1Out, nullptr, &m1Si),
					L"Round-3 MEDIUM-1: prepacked prevPeak2+carry ProcessFrameGpu failed");
				Assert::IsTrue(m1Out.succeeded && m1Out.carryUsed && m1Out.activeRefCount == 2u,
					L"Round-3 MEDIUM-1: must fuse next + carry (2 refs) while skipping slotless prevPeak2");
				Assert::IsTrue(m1Out.motionStandInRefs >= 1u,
					L"Round-3 MEDIUM-1: skipped prevPeak2 under 3*cw prepacked motion must increment motionStandInRefs >= 1");
				Assert::IsTrue(m1Si.IsActive(StandInKind::MotionFieldStandIn),
					L"Round-3 MEDIUM-1: skipped prevPeak2 under 3*cw prepacked motion must engage StandInKind::MotionFieldStandIn");

				TdV2Plane m1OutY;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outYTex.tex, w, h, m1OutY));
				const double m1ParityErr = MaxAbsDiffFull(m1OutY, cpuRes1.outputY);
				Assert::IsTrue(m1ParityErr < kGpuCpuParityTol,
					FormatMsg("Round-3 MEDIUM-1: carry slot-2 parity |GPU-CPU|=%.6f >= 1e-3 (carry hijacked onto poisoned slot 0?)",
						m1ParityErr).c_str());
			}

			// 3. Strict dimension-mismatch rejection tests for motionVecTex, motionMetaTex, and cellPriorTex!
			OwnedTex badVecTex(ctx.gpu), badMetaTex(ctx.gpu), badPriorTex(ctx.gpu);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, badVecTex.tex, 2 * cw, ch, fmtRGBA32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, badMetaTex.tex, 3 * cw, ch + 1, fmtRG32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, badPriorTex.tex, cw + 1, ch, fmtRG32, true, false, true, false));

			struct BadDimCase { const char* name; pl_tex mv; pl_tex mm; pl_tex cp; };
			const BadDimCase badDims[3] = {
				{ "motionVecTex-badW",   badVecTex.tex,  motMetaTex.tex, priorTex.tex },
				{ "motionMetaTex-badH",  motVecTex.tex,  badMetaTex.tex, priorTex.tex },
				{ "cellPriorTex-badW",   motVecTex.tex,  motMetaTex.tex, badPriorTex.tex }
			};
			for (const BadDimCase& bc : badDims)
			{
				GpuFrameInput badIn = zIn1;
				badIn.motionVecTex = bc.mv;
				badIn.motionMetaTex = bc.mm;
				badIn.cellPriorTex = bc.cp;
				GpuFrameOutput badOut;
				badOut.outputYTex = outYTex.tex;
				StandInRegistry badSi;
				const uint64_t fBefore = zcGuard.engine.Failures();
				const bool ok = zcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, badIn, badOut, nullptr, &badSi);
				Assert::IsFalse(ok, FormatTagMsg(bc.name, "Mis-sized prepacked texture must fail visibly").c_str());
				Assert::IsFalse(badOut.succeeded, FormatTagMsg(bc.name, "out.succeeded must be false").c_str());
				Assert::IsFalse(badOut.lastError.empty(), FormatTagMsg(bc.name, "out.lastError must be populated").c_str());
				Assert::IsTrue(badSi.IsActive(StandInKind::GpuDispatchFailed),
					FormatTagMsg(bc.name, "Must engage StandInKind::GpuDispatchFailed").c_str());
				Assert::AreEqual(fBefore + 1u, zcGuard.engine.Failures(),
					FormatTagMsg(bc.name, "Must increment Failures()").c_str());
			}
			ctx.AssertCleanLog("PrepackedMotionFixedSlotsPrevNullAndTextureDimensionGuards");
		}

		// =========================================================================
		// 11. H6: ProcessFrameGpu Rejects Any Input/Output pl_tex Aliasing Visibly
		//     (StandInKind::GpuInputOutputAlias) + Live WARP SRV/UAV Hazard Proof
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ProcessFrameGpuRejectsInputOutputTextureAliasingVisibly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProcessFrameGpuRejectsInputOutputTextureAliasingVisibly)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			struct OwnedTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit OwnedTex(pl_gpu g) : gpu(g) {}
				~OwnedTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				OwnedTex(const OwnedTex&) = delete;
				OwnedTex& operator=(const OwnedTex&) = delete;
			};

			const int w = 64, h = 64;
			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			Assert::IsNotNull(fmtR32);

			// ---- MANDATORY NEGATIVE CONTROL (Real D3D11 WARP SRV/UAV aliasing hazard proof):
			//      Binding the SAME R32F texture (filled with 420.0f) as both sampled and storage in a raw compute pass
			//      either fails dispatch or reads back corrupted/zeroed data (D3D11 unbinds SRV when UAV aliases)! ----
			{
				OwnedTex aliasRaw(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, aliasRaw.tex, 4, 1, fmtR32, true, true, true, true));
				const float initVals[4] = { 420.0f, 420.0f, 420.0f, 420.0f };
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, aliasRaw.tex, initVals));
				const char* rawAliasBody = R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x >= 4 || p.y >= 1) return;
float v = texelFetch(src_alias, p, 0).x;
imageStore(dst_alias, p, vec4(v + 1.0, 0.0, 0.0, 0.0));
)GLSL";
				pl_shader_desc rawD[2] = {
					VpvGpu::Sampled("src_alias", aliasRaw.tex),
					VpvGpu::Storage("dst_alias", aliasRaw.tex)
				};
				const bool rawOk = VpvGpu::Pass(ctx.dispatch, "td_v2_negctrl_srv_uav_alias", "", rawAliasBody,
				                                rawD, 2, nullptr, 0, 1, 1, 0, 4, 1);
				float gotVals[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				const bool dlOk = rawOk && Detail::DownloadFloats(ctx.gpu, aliasRaw.tex, gotVals);
				const bool corrupted = !dlOk || (std::fabs(gotVals[0] - 421.0f) > 0.5f);
				Assert::IsTrue(corrupted,
					FormatMsg("H6 negative control: raw D3D11 SRV/UAV alias unexpectedly produced %.2f (expected fail or corrupted != 421)",
						static_cast<double>(gotVals[0])).c_str());
				Assert::IsFalse(ctx.capturedLog.empty(),
					L"H6 negative control: raw SRV/UAV alias must trigger libplacebo validation warning/error");
				ctx.capturedLog.clear();
			}

			ComplexSceneBundle f1 = BuildComplexFrame(1, 1.5, 0.5, false);
			OwnedTex recTex(ctx.gpu), cleanTex(ctx.gpu), prevTex(ctx.gpu), nextTex(ctx.gpu);
			OwnedTex outYTex(ctx.gpu), outCleanTex(ctx.gpu);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, recTex.tex, w, h, fmtR32, true, true, true, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, cleanTex.tex, w, h, fmtR32, true, true, true, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, prevTex.tex, w, h, fmtR32, true, true, true, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, nextTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCleanTex.tex, w, h, fmtR32, true, true, false, true));

			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, f1.receivedY));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, cleanTex.tex, f1.curClean));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, prevTex.tex, f1.prevClean));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, nextTex.tex, f1.nextClean));

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = false;
			GpuEngineGuard guard(ctx.gpu, cfg);

			GpuFrameInput baseIn;
			baseIn.seq = 1100; baseIn.w = w; baseIn.h = h;
			baseIn.receivedYTex = recTex.tex;
			baseIn.cleanYTex = cleanTex.tex;
			baseIn.hasCleanSplit = true;
			baseIn.activeRect = f1.active;
			baseIn.prevPeak = { prevTex.tex, &f1.prevMf, false };
			baseIn.nextPeak = { nextTex.tex, &f1.nextMf, false };
			baseIn.hasStepPrior = true;
			baseIn.estimatedStepDelta = 24.0;
			baseIn.zeroCoeffFraction = 0.35;

			struct AliasCase { const char* name; pl_tex outY; pl_tex outClean; };
			const AliasCase cases[5] = {
				{ "recY==outY",         recTex.tex,   outCleanTex.tex },
				{ "curClean==outClean", outYTex.tex,  cleanTex.tex    },
				{ "recY==outClean",     outYTex.tex,  recTex.tex      },
				{ "prevPeak==outY",     prevTex.tex,  outCleanTex.tex },
				{ "outY==outClean",     outYTex.tex,  outYTex.tex     }
			};

			for (const AliasCase& ac : cases)
			{
				GpuFrameOutput out;
				out.outputYTex = ac.outY;
				out.outputCleanTex = ac.outClean;
				StandInRegistry si;
				const uint64_t failsBefore = guard.engine.Failures();
				const bool ok = guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, baseIn, out, nullptr, &si);
				Assert::IsFalse(ok, FormatTagMsg(ac.name, "Aliased ProcessFrameGpu must return false").c_str());
				Assert::IsFalse(out.succeeded, FormatTagMsg(ac.name, "Aliased out.succeeded must be false").c_str());
				Assert::AreEqual(0, out.dispatchCount, FormatTagMsg(ac.name, "Aliased ProcessFrameGpu must issue 0 dispatches").c_str());
				Assert::IsFalse(out.lastError.empty(), FormatTagMsg(ac.name, "Aliased out.lastError must be set").c_str());
				Assert::IsTrue(si.IsActive(StandInKind::GpuInputOutputAlias),
					FormatTagMsg(ac.name, "Aliased ProcessFrameGpu MUST engage StandInKind::GpuInputOutputAlias").c_str());
				Assert::AreEqual(failsBefore + 1u, guard.engine.Failures(),
					FormatTagMsg(ac.name, "Aliased ProcessFrameGpu must increment Failures()").c_str());
			}

			// LOW-4: Aliasing on the seed/cut path (prevPeak==null, nextPeak==null, curClean==outClean & outY==outClean)
			// must ALSO fail visibly with StandInKind::GpuInputOutputAlias and ZERO dispatches!
			for (bool isCut : { false, true })
			{
				GpuFrameInput seedAliasIn = baseIn;
				seedAliasIn.seq = isCut ? 1102 : 1101;
				seedAliasIn.prevPeak = { nullptr, nullptr, false };
				seedAliasIn.nextPeak = { nullptr, nullptr, false };
				seedAliasIn.isCutOrSpanInvalid = isCut;
				GpuFrameOutput seedOut;
				seedOut.outputYTex = outYTex.tex;
				seedOut.outputCleanTex = cleanTex.tex; // Aliased with curCleanTex!
				StandInRegistry seedSi;
				const uint64_t failsBefore = guard.engine.Failures();
				const bool ok = guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, seedAliasIn, seedOut, nullptr, &seedSi);
				Assert::IsFalse(ok, L"LOW-4: Seed/cut curClean==outClean alias must return false");
				Assert::IsFalse(seedOut.succeeded, L"LOW-4: Seed/cut alias must set succeeded=false");
				Assert::AreEqual(0, seedOut.dispatchCount, L"LOW-4: Seed/cut alias must issue 0 dispatches");
				Assert::IsTrue(seedSi.IsActive(StandInKind::GpuInputOutputAlias),
					L"LOW-4: Seed/cut alias must engage StandInKind::GpuInputOutputAlias");
				Assert::AreEqual(failsBefore + 1u, guard.engine.Failures(),
					L"LOW-4: Seed/cut alias must increment Failures()");
			}

			// Positive control: exact same input with DISTINCT output textures succeeds cleanly!
			{
				GpuFrameOutput okOut;
				okOut.outputYTex = outYTex.tex;
				okOut.outputCleanTex = outCleanTex.tex;
				StandInRegistry okSi;
				Assert::IsTrue(guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, baseIn, okOut, nullptr, &okSi),
					L"H6 positive control: distinct input/output textures must succeed");
				Assert::IsTrue(okOut.succeeded);
				Assert::IsFalse(okSi.IsActive(StandInKind::GpuInputOutputAlias));
				TdV2Plane dlY;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outYTex.tex, w, h, dlY));
				Assert::IsTrue(MaxAbsDiffRect(dlY, f1.receivedY, f1.active) > 2.0,
					L"H6 positive control: distinct output must apply genuine repair");
			}
			ctx.AssertCleanLog("ProcessFrameGpuRejectsInputOutputTextureAliasingVisibly");
		}

		// =========================================================================
		// 12. H13 GPU: Pass-1 Face Mask (CPU-upload faceMask & Zero-Copy faceMaskTex)
		//     Forces Exact delta == 0 (out == in) and Engages StandInKind::FaceNonRigidMask
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuPass1FaceMaskForcesExactZeroDeltaOnCpuUploadAndZeroCopy)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuPass1FaceMaskForcesExactZeroDeltaOnCpuUploadAndZeroCopy)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			struct OwnedTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit OwnedTex(pl_gpu g) : gpu(g) {}
				~OwnedTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				OwnedTex(const OwnedTex&) = delete;
				OwnedTex& operator=(const OwnedTex&) = delete;
			};

			const int w = 64, h = 64;
			const int cw = w / 16, ch = h / 16;
			const ActiveRect full = ActiveRect::Full(w, h);
			const ActiveRect faceRect{ 16, 16, 48, 48 }; // Central 2x2 face cells: (1,1),(2,1),(1,2),(2,2)
			const ActiveRect bgRect{ 0, 0, 16, 16 };     // Unmasked background cell (0,0)

			const double dx = 1.5, dy = 0.5;
			const TdV2Plane mCur  = RenderScene(w, h, 1.0 * dx, 1.0 * dy);
			const TdV2Plane mPrev = RenderScene(w, h, 0.0, 0.0);
			const TdV2Plane mNext = RenderScene(w, h, 2.0 * dx, 2.0 * dy);
			const TdV2Plane curRec  = AddCodingDamage(mCur,  8.0, 12001u, 0.25, full);
			const TdV2Plane prevRef = AddCodingDamage(mPrev, 1.2, 12002u, 0.0,  full);
			const TdV2Plane nextRef = AddCodingDamage(mNext, 1.2, 12003u, 0.0,  full);
			const CellMotionField prevMf = CellMotionField::Uniform(cw, ch, -dx, -dy, -dx, -dy, RegionMotionClass::Camera);
			const CellMotionField nextMf = CellMotionField::Uniform(cw, ch, +dx, +dy, +dx, +dy, RegionMotionClass::Camera);

			std::vector<uint8_t> faceMask(static_cast<size_t>(cw * ch), 0u);
			faceMask[1u * cw + 1u] = 1u;
			faceMask[1u * cw + 2u] = 1u;
			faceMask[2u * cw + 1u] = 1u;
			faceMask[2u * cw + 2u] = 1u;

			FrameProcessInput in;
			in.seq = 1200;
			in.receivedY = curRec;
			in.hasCleanSplit = true;
			in.cleanY = curRec;
			in.activeRect = full;
			in.prevPeak = { &prevRef, &prevMf, false };
			in.nextPeak = { &nextRef, &nextMf, false };
			in.hasStepPrior = true;
			in.estimatedStepDelta = 24.0;
			in.zeroCoeffFraction = 0.35;
			in.faceMask = &faceMask;

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = false;

			// 1. CPU reference vs GPU CPU-upload path (faceMask)
			TdV2ReferenceEngine cpuEng(cfg);
			GpuEngineGuard gpuGuard(ctx.gpu, cfg);
			StandInRegistry cpuSi, gpuSi;
			const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, &cpuSi);
			const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &gpuSi);

			TdV2Plane curRecF32(w, h, 0.0);
			for (size_t i = 0; i < curRec.v.size(); ++i)
				curRecF32.v[i] = static_cast<double>(static_cast<float>(curRec.v[i]));

			AssertCpuGpuFrameParity(cpuRes, gpuRes, curRec, curRec, full, "H13-CpuUploadFaceMask");
			Assert::IsTrue(cpuSi.IsActive(StandInKind::FaceNonRigidMask), L"CPU must engage FaceNonRigidMask");
			Assert::IsTrue(gpuSi.IsActive(StandInKind::FaceNonRigidMask), L"GPU CPU-upload must engage FaceNonRigidMask");
			Assert::AreEqual(0.0, MaxAbsPlane(gpuRes.tdDelta, faceRect), L"CPU-upload masked face tdDelta must be exact 0.0");
			Assert::AreEqual(0.0, MaxAbsDiffRect(gpuRes.outputY, curRecF32, faceRect),
				L"CPU-upload masked face outputY must equal R32F receivedY bit-exact");
			Assert::IsTrue(MaxAbsPlane(gpuRes.tdDelta, bgRect) > 1.5,
				L"Unmasked background cell must still receive active repair (> 1.5 codes)");

			// 2. Zero-copy GPU path with pl_tex faceMaskTex (cw x ch R32F)
			const pl_fmt fmtR32  = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			OwnedTex recTex(ctx.gpu), prevTex(ctx.gpu), nextTex(ctx.gpu), maskTex(ctx.gpu);
			OwnedTex outYTex(ctx.gpu), outCleanTex(ctx.gpu), outDeltaTex(ctx.gpu);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, recTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, prevTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, nextTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, maskTex.tex, cw, ch, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCleanTex.tex, w, h, fmtR32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDeltaTex.tex, w, h, fmtRG32, true, true, false, true));

			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, curRec));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, prevTex.tex, prevRef));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, nextTex.tex, nextRef));
			std::vector<float> maskFloats(static_cast<size_t>(cw * ch), 0.0f);
			for (size_t i = 0; i < faceMask.size(); ++i)
				maskFloats[i] = faceMask[i] ? 1.0f : 0.0f;
			Assert::IsTrue(Detail::UploadFloats(ctx.gpu, maskTex.tex, maskFloats.data()));

			GpuFrameInput zIn;
			zIn.seq = 1201; zIn.w = w; zIn.h = h;
			zIn.receivedYTex = recTex.tex;
			zIn.cleanYTex = recTex.tex;
			zIn.hasCleanSplit = true;
			zIn.activeRect = full;
			zIn.prevPeak = { prevTex.tex, &prevMf, false };
			zIn.nextPeak = { nextTex.tex, &nextMf, false };
			zIn.faceMaskTex = maskTex.tex;
			zIn.hasStepPrior = true;
			zIn.estimatedStepDelta = 24.0;
			zIn.zeroCoeffFraction = 0.35;

			GpuFrameOutput zOut;
			zOut.outputYTex = outYTex.tex;
			zOut.outputCleanTex = outCleanTex.tex;
			zOut.tdDeltaTex = outDeltaTex.tex;
			zOut.readbackCellDiagnostics = true;

			StandInRegistry zcSi;
			Assert::IsTrue(gpuGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zIn, zOut, nullptr, &zcSi),
				L"H13: zero-copy ProcessFrameGpu with faceMaskTex failed");
			Assert::IsTrue(zcSi.IsActive(StandInKind::FaceNonRigidMask),
				L"H13: zero-copy faceMaskTex MUST engage StandInKind::FaceNonRigidMask");

			TdV2Plane zOutY, zDelta;
			bool anyBnd = false;
			Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outYTex.tex, w, h, zOutY));
			Assert::IsTrue(Detail::DownloadDeltaRG32F(ctx.gpu, outDeltaTex.tex, w, h, zDelta, anyBnd));
			Assert::AreEqual(0.0, MaxAbsPlane(zDelta, faceRect), L"Zero-copy masked face tdDelta must be exact 0.0");
			Assert::AreEqual(0.0, MaxAbsDiffRect(zOutY, curRecF32, faceRect),
				L"Zero-copy masked face outputY must equal R32F receivedY bit-exact");
			Assert::IsTrue(MaxAbsDiffFull(zOutY, gpuRes.outputY) <= 1e-4,
				L"Zero-copy faceMaskTex outputY must match CPU-upload faceMask within 1e-4");

			// 3. NEGATIVE CONTROL (Rule 3): Exact same GPU inputs WITHOUT faceMask / faceMaskTex produce
			//    large non-zero delta (> 2.0 codes) on the exact same face cells!
			{
				FrameProcessInput unmaskedIn = in;
				unmaskedIn.faceMask = nullptr;
				StandInRegistry umSi;
				const GpuProcessResult umRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, unmaskedIn, nullptr, &umSi);
				Assert::IsTrue(umRes.succeeded);
				Assert::IsFalse(umSi.IsActive(StandInKind::FaceNonRigidMask),
					L"Negative control: unmasked run must NOT engage FaceNonRigidMask");
				Assert::IsTrue(MaxAbsPlane(umRes.tdDelta, faceRect) > 2.0,
					L"Negative control: unmasked GPU run must produce non-zero delta (> 2.0 codes) on face cells");
				Assert::IsTrue(MaxAbsDiffRect(umRes.outputY, curRec, faceRect) > 2.0,
					L"Negative control: unmasked GPU run must modify face cells (> 2.0 codes)");
			}
			ctx.AssertCleanLog("GpuPass1FaceMaskForcesExactZeroDeltaOnCpuUploadAndZeroCopy");
		}

		// =========================================================================
		// 13. GPU Hygiene & Geometry:
		//     (a) Cut/Seed path zeros pre-dirtied tdDelta/tdMaps/diag & populates out.tdMaps
		//     (b) Zero-copy rejects mis-sized ref textures visibly
		//     (c) Zero-copy closes single injected NaN cleanly without 7x7 NaN spread
		//     (d) Non-16-multiple geometry (70x54, pillarbox+letterbox [8..62)x[4..50))
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCutSeedZeroHygieneZeroCopyRefValidationSingleNanClosureAndNon16PillarboxGeometry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCutSeedZeroHygieneZeroCopyRefValidationSingleNanClosureAndNon16PillarboxGeometry)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			struct OwnedTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit OwnedTex(pl_gpu g) : gpu(g) {}
				~OwnedTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				OwnedTex(const OwnedTex&) = delete;
				OwnedTex& operator=(const OwnedTex&) = delete;
			};

			const pl_fmt fmtR32    = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32   = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, kTdMapsTexFormat);
			Assert::IsNotNull(fmtR32); Assert::IsNotNull(fmtRG32); Assert::IsNotNull(fmtRGBA32); Assert::IsNotNull(fmtTdMaps);

			// ---- Part A: Cut/Seed Path Explicitly Zeros Pre-Dirtied Outputs & Populates out.tdMaps ----
			{
				const int w = 64, h = 64, cw = 4, ch = 4;
				OwnedTex recTex(ctx.gpu), outYTex(ctx.gpu), outCleanTex(ctx.gpu);
				OwnedTex outDeltaTex(ctx.gpu), outMapsTex(ctx.gpu), outDiagTex(ctx.gpu), outGuardTex(ctx.gpu), outWarpDiagTex(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, recTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCleanTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDeltaTex.tex, w, h, fmtRG32, true, true, true, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outMapsTex.tex, cw, 3 * ch, fmtTdMaps, true, true, true, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDiagTex.tex, cw, ch, fmtRGBA32, true, true, true, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outGuardTex.tex, cw, ch, fmtRG32, true, true, true, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outWarpDiagTex.tex, cw, ch, fmtRG32, true, true, true, true));

				const TdV2Plane frame0 = RenderScene(w, h, 0.0, 0.0);
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, frame0));

				auto dirtyAllTargets = [&]()
				{
					std::vector<float> dDelta(static_cast<size_t>(w * h * 2), 99.0f);
					// IEEE-754 binary16 encoding of 99.0h = 0x5630u (C21 RGBA16F td.maps target)
					std::vector<uint16_t> dMapsH(static_cast<size_t>(cw * 3 * ch * 4), static_cast<uint16_t>(0x5630u));
					std::vector<float> dDiag(static_cast<size_t>(cw * ch * 4), 99.0f);
					std::vector<float> dCell2(static_cast<size_t>(cw * ch * 2), 99.0f);
					Assert::IsTrue(Detail::UploadFloats(ctx.gpu, outDeltaTex.tex, dDelta.data()));
					pl_tex_transfer_params xferMaps{};
					xferMaps.tex = outMapsTex.tex;
					xferMaps.ptr = dMapsH.data();
					Assert::IsTrue(pl_tex_upload(ctx.gpu, &xferMaps), L"RGBA16F outMapsTex sentinel upload failed");
					Assert::IsTrue(Detail::UploadFloats(ctx.gpu, outDiagTex.tex, dDiag.data()));
					Assert::IsTrue(Detail::UploadFloats(ctx.gpu, outGuardTex.tex, dCell2.data()));
					Assert::IsTrue(Detail::UploadFloats(ctx.gpu, outWarpDiagTex.tex, dCell2.data()));
					// Negative control: confirm sentinel 99.0f is genuinely present on GPU before cut/seed!
					std::vector<float> checkDelta(static_cast<size_t>(w * h * 2), 0.0f);
					Assert::IsTrue(Detail::DownloadFloats(ctx.gpu, outDeltaTex.tex, checkDelta.data()));
					Assert::AreEqual(99.0f, checkDelta[0], L"Setup: pre-dirtied sentinel must be 99.0f");
					std::vector<float> checkMaps(static_cast<size_t>(cw * 3 * ch * 4), 0.0f);
					Assert::IsTrue(Detail::DownloadTdMapsFloats(ctx.gpu, outMapsTex.tex, checkMaps.data()));
					Assert::AreEqual(99.0f, checkMaps[0], L"Setup: pre-dirtied RGBA16F outMapsTex sentinel must be 99.0f");
				};

				auto assertAllTargetsZeroed = [&](const GpuFrameOutput& out, const wchar_t* tag)
				{
					Assert::IsTrue(out.succeeded, tag);
					Assert::AreEqual(static_cast<size_t>(cw * ch), out.tdMaps.size(),
						L"Cut/seed with readbackCellDiagnostics=true must populate non-empty out.tdMaps");
					for (const auto& blk : out.tdMaps)
						Assert::AreEqual(0.0f, blk.f[TdMapsView::kValidity], L"Cut/seed out.tdMaps kValidity must be 0.0f");

					auto checkTexZero = [&](pl_tex tex, size_t nFloats, const wchar_t* label)
					{
						std::vector<float> buf(nFloats, 1.0f);
						Assert::IsTrue(Detail::DownloadFloats(ctx.gpu, tex, buf.data()), label);
						for (float v : buf)
							Assert::AreEqual(0.0f, v, label);
					};
					checkTexZero(outDeltaTex.tex, static_cast<size_t>(w * h * 2), L"Cut/seed must zero tdDeltaTex");
					{
						std::vector<float> mapsBuf(static_cast<size_t>(cw * 3 * ch * 4), 1.0f);
						Assert::IsTrue(Detail::DownloadTdMapsFloats(ctx.gpu, outMapsTex.tex, mapsBuf.data()),
							L"Cut/seed RGBA16F tdMapsTex download failed");
						for (float v : mapsBuf)
							Assert::AreEqual(0.0f, v, L"Cut/seed must zero RGBA16F tdMapsTex");
					}
					checkTexZero(outDiagTex.tex, static_cast<size_t>(cw * ch * 4), L"Cut/seed must zero diagFlagsTex");
					checkTexZero(outGuardTex.tex, static_cast<size_t>(cw * ch * 2), L"Cut/seed must zero guardCellTex");
					checkTexZero(outWarpDiagTex.tex, static_cast<size_t>(cw * ch * 2), L"Cut/seed must zero warpDiagTex");
				};

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = true;
				GpuEngineGuard guard(ctx.gpu, cfg);

				for (bool isCut : { false, true })
				{
					dirtyAllTargets();
					GpuFrameInput zIn;
					zIn.seq = isCut ? 1302 : 1301;
					zIn.w = w; zIn.h = h;
					zIn.receivedYTex = recTex.tex;
					zIn.cleanYTex = recTex.tex;
					zIn.hasCleanSplit = true;
					zIn.activeRect = ActiveRect::Full(w, h);
					zIn.isCutOrSpanInvalid = isCut;

					GpuFrameOutput zOut;
					zOut.outputYTex = outYTex.tex;
					zOut.outputCleanTex = outCleanTex.tex;
					zOut.tdDeltaTex = outDeltaTex.tex;
					zOut.tdMapsTex = outMapsTex.tex;
					zOut.diagFlagsTex = outDiagTex.tex;
					zOut.guardCellTex = outGuardTex.tex;
					zOut.warpDiagTex = outWarpDiagTex.tex;
					zOut.readbackCellDiagnostics = true;

					Assert::IsTrue(guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, zIn, zOut, nullptr, nullptr),
						isCut ? L"Cut ProcessFrameGpu failed" : L"Seed ProcessFrameGpu failed");
					assertAllTargetsZeroed(zOut, isCut ? L"Cut hygiene failed" : L"Seed hygiene failed");
				}
			}

			// ---- Part B & C: Zero-Copy Ref Dimension Validation & Single-NaN Closure (No 7x7 Spread!) ----
			{
				const int w = 64, h = 64, cw = 4, ch = 4;
				const ActiveRect full = ActiveRect::Full(w, h);
				const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

				OwnedTex recTex(ctx.gpu), cleanTex(ctx.gpu), goodRefTex(ctx.gpu), wrongRefTex(ctx.gpu);
				OwnedTex outYTex(ctx.gpu), outCleanTex(ctx.gpu), outDeltaTex(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, recTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, cleanTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, goodRefTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, wrongRefTex.tex, 32, 32, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCleanTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDeltaTex.tex, w, h, fmtRG32, true, true, false, true));

				const TdV2Plane baseScene = RenderScene(w, h, 0.0, 0.0);
				const TdV2Plane curNoisy  = AddCodingDamage(baseScene, 7.0, 1310u, 0.2, full);
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, recTex.tex, curNoisy));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, cleanTex.tex, curNoisy));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, goodRefTex.tex, baseScene));

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;
				GpuEngineGuard guard(ctx.gpu, cfg);

				// (B) Mis-sized ref texture (32x32 for 64x64 frame) rejected visibly for BOTH prevPeak and nextPeak!
				for (bool testNext : { false, true })
				{
					GpuFrameInput badRefIn;
					badRefIn.seq = testNext ? 1312 : 1311;
					badRefIn.w = w; badRefIn.h = h;
					badRefIn.receivedYTex = recTex.tex;
					badRefIn.cleanYTex = cleanTex.tex;
					badRefIn.hasCleanSplit = true;
					badRefIn.activeRect = full;
					badRefIn.prevPeak = { testNext ? goodRefTex.tex : wrongRefTex.tex, &stillMf, false };
					badRefIn.nextPeak = { testNext ? wrongRefTex.tex : goodRefTex.tex, &stillMf, false };
					GpuFrameOutput badOut;
					badOut.outputYTex = outYTex.tex;
					StandInRegistry badSi;
					const bool ok = guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, badRefIn, badOut, nullptr, &badSi);
					Assert::IsFalse(ok, L"Zero-copy mis-sized ref texture must return false");
					Assert::IsFalse(badOut.succeeded, L"Zero-copy mis-sized ref texture must set succeeded=false");
					Assert::IsFalse(badOut.lastError.empty(), L"Zero-copy mis-sized ref texture must set lastError");
					Assert::IsTrue(badSi.IsActive(StandInKind::GpuDispatchFailed),
						L"Zero-copy mis-sized ref texture must engage GpuDispatchFailed");
				}

				// (C) PROD-9.1 / #8: Non-Vacuous Paired Finite-Baseline A2e/EB Blast-Radius Isolation on Zero-Copy GPU!
				//     Uses a 224x224 (14x14 cell) periodic 16x16-tiled scene with distinct refA != refB and hasStepPrior=false
				//     so useA2ePrior + Empirical-Bayes shrinkage genuinely run. A single injected NaN at (4, 4) in cell (0, 0) MUST:
				//       1. Engage StandInKind::NonFiniteClosure and report nonFiniteCells >= 1.
				//       2. Hard-close poisoned cell (0, 0) to exact tdDelta == 0.0 (outputY == receivedY bit-for-bit).
				//       3. Produce exact 0.0 diff vs paired finite baseline on all distant cells outside local filter+pool
				//          support (cx >= 8 && cy >= 8, pixels [128..224)x[128..224), zero A2e/EB/5x5 blast-radius spread!).
				//       4. Keep seq + 1 (finite inputs) carry state uncontaminated (exact 0.0 diff on [128..224)x[128..224)).
				{
					const int isoW = 224, isoH = 224, isoCw = 14, isoCh = 14;
					const ActiveRect isoFull = ActiveRect::Full(isoW, isoH);
					const CellMotionField isoStill = CellMotionField::Uniform(isoCw, isoCh, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

					TdV2Plane isoCur(isoW, isoH, 0.0), isoCur2(isoW, isoH, 0.0);
					TdV2Plane isoRefA(isoW, isoH, 0.0), isoRefB(isoW, isoH, 0.0);
					for (int y = 0; y < isoH; ++y)
					{
						const int ty = y & 15;
						for (int x = 0; x < isoW; ++x)
						{
							const int tx = x & 15;
							const double masterV = 500.0 + 40.0 * std::sin(2.0 * kPi * tx / 16.0) * std::cos(2.0 * kPi * ty / 16.0);
							const double mCur = 8.0 * std::cos(2.0 * kPi * (tx + 0.5) / 4.0) * std::cos(2.0 * kPi * (ty + 0.5) / 4.0);
							const double mA = 3.0 * std::cos(2.0 * kPi * (tx + 0.5) / 4.0);
							const double mB = 3.0 * std::cos(2.0 * kPi * (ty + 0.5) / 4.0);
							const double hCur = 8.0 * static_cast<double>((((tx + ty) & 1) * 2) - 1);
							const double hA = 3.0 * static_cast<double>(((tx & 1) * 2) - 1);
							const double hB = 3.0 * static_cast<double>(((ty & 1) * 2) - 1);
							isoCur.at(x, y)  = static_cast<double>(static_cast<float>(masterV + 9.0 + mCur + hCur));
							isoCur2.at(x, y) = static_cast<double>(static_cast<float>(masterV - 8.0 - 0.85 * mCur - 0.85 * hCur));
							isoRefA.at(x, y) = static_cast<double>(static_cast<float>(masterV + 2.5 + mA + hA));
							isoRefB.at(x, y) = static_cast<double>(static_cast<float>(masterV - 2.5 + mB + hB));
						}
					}
					TdV2Plane isoNanCur = isoCur;
					isoNanCur.at(4, 4) = std::numeric_limits<double>::quiet_NaN();

					// Negative control (Rule 3): unguarded Gaussian band decomposition spreads 1 NaN into >= 7x7 (49-px) NaN block!
					{
						const ThreeBandPlanes unguardedBands = DecomposeActiveBands(isoNanCur, isoFull);
						size_t spreadNaNs = 0;
						for (int y = 1; y <= 7; ++y)
							for (int x = 1; x <= 7; ++x)
								if (!std::isfinite(unguardedBands.H.at(x, y)) || !std::isfinite(unguardedBands.M.at(x, y)))
									++spreadNaNs;
						Assert::AreEqual(static_cast<size_t>(49u), spreadNaNs,
							L"Negative control: unguarded Gaussian blur of single NaN must poison all 49 pixels in 7x7 block");
					}

					OwnedTex tIsoRec(ctx.gpu), tIsoCleanFin(ctx.gpu), tIsoCleanNan(ctx.gpu), tIsoClean2(ctx.gpu);
					OwnedTex tIsoRefA(ctx.gpu), tIsoRefB(ctx.gpu);
					OwnedTex tIsoOutYFin(ctx.gpu), tIsoOutYNoA2e(ctx.gpu), tIsoOutYNan(ctx.gpu), tIsoOutCleanNan(ctx.gpu), tIsoDeltaNan(ctx.gpu);
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoRec.tex, isoW, isoH, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoCleanFin.tex, isoW, isoH, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoCleanNan.tex, isoW, isoH, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoClean2.tex, isoW, isoH, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoRefA.tex, isoW, isoH, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoRefB.tex, isoW, isoH, fmtR32, true, false, true, false));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoOutYFin.tex, isoW, isoH, fmtR32, true, true, false, true));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoOutYNoA2e.tex, isoW, isoH, fmtR32, true, true, false, true));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoOutYNan.tex, isoW, isoH, fmtR32, true, true, false, true));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoOutCleanNan.tex, isoW, isoH, fmtR32, true, true, false, true));
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tIsoDeltaNan.tex, isoW, isoH, fmtRG32, true, true, false, true));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tIsoRec.tex, isoCur));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tIsoCleanFin.tex, isoCur));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tIsoCleanNan.tex, isoNanCur));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tIsoClean2.tex, isoCur2));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tIsoRefA.tex, isoRefA));
					Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tIsoRefB.tex, isoRefB));

					Config cfgIso = MakePreset(Preset::Reference, Mode::On);
					cfgIso.enableLongAnchor = false;
					cfgIso.enableCarryForward = true;
					cfgIso.enableA2eEmpiricalPrior = true;
					cfgIso.enableEmpiricalBayesShrinkage = true;

					// Non-vacuity check 1: verify CPU A2e empiricalOwnError.valid == true on this exact distinct-ref scene!
					{
						FrameProcessInput cpuCheckIn{};
						cpuCheckIn.seq = 1313u;
						cpuCheckIn.receivedY = isoCur;
						cpuCheckIn.cleanY = isoCur;
						cpuCheckIn.hasCleanSplit = true;
						cpuCheckIn.activeRect = isoFull;
						cpuCheckIn.prevPeak = { &isoRefA, &isoStill, false };
						cpuCheckIn.nextPeak = { &isoRefB, &isoStill, false };
						cpuCheckIn.hasStepPrior = false;
						const FrameProcessResult cpuCheckRes = TdV2ReferenceEngine(cfgIso).ProcessFrame(cpuCheckIn);
						Assert::IsTrue(cpuCheckRes.empiricalOwnError.valid,
							L"Non-vacuity: distinct periodic refs with hasStepPrior=false must produce valid A2e empiricalOwnError");
					}

					Config cfgNoA2e = cfgIso;
					cfgNoA2e.enableA2eEmpiricalPrior = false;
					cfgNoA2e.enableEmpiricalBayesShrinkage = false;

					GpuEngineGuard guardFin(ctx.gpu, cfgIso);
					GpuEngineGuard guardNoA2e(ctx.gpu, cfgNoA2e);
					GpuEngineGuard guardNan(ctx.gpu, cfgIso);

					auto buildIsoIn = [&](uint64_t seq, pl_tex recT, pl_tex clnT) -> GpuFrameInput
					{
						GpuFrameInput gi{};
						gi.seq = seq; gi.w = isoW; gi.h = isoH;
						gi.receivedYTex = recT;
						gi.cleanYTex = clnT;
						gi.hasCleanSplit = true;
						gi.activeRect = isoFull;
						gi.prevPeak = { tIsoRefA.tex, &isoStill, false };
						gi.nextPeak = { tIsoRefB.tex, &isoStill, false };
						gi.hasStepPrior = false; // Force A2e empirical prior + EB shrinkage active!
						return gi;
					};

					GpuFrameOutput finOut1{}, noA2eOut1{}, nanOut1{};
					finOut1.outputYTex = tIsoOutYFin.tex;
					noA2eOut1.outputYTex = tIsoOutYNoA2e.tex;
					nanOut1.outputYTex = tIsoOutYNan.tex;
					nanOut1.outputCleanTex = tIsoOutCleanNan.tex;
					nanOut1.tdDeltaTex = tIsoDeltaNan.tex;
					nanOut1.readbackCellDiagnostics = true;
					StandInRegistry nanSi;

					Assert::IsTrue(guardFin.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, buildIsoIn(1313u, tIsoRec.tex, tIsoCleanFin.tex), finOut1, nullptr, nullptr));
					Assert::IsTrue(guardNoA2e.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, buildIsoIn(1313u, tIsoRec.tex, tIsoCleanFin.tex), noA2eOut1, nullptr, nullptr));
					Assert::IsTrue(guardNan.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, buildIsoIn(1313u, tIsoRec.tex, tIsoCleanNan.tex), nanOut1, nullptr, &nanSi),
						L"Zero-copy single injected NaN must complete cleanly");
					Assert::IsTrue(nanOut1.nonFiniteCells >= 1u, L"Zero-copy single NaN must report nonFiniteCells >= 1");
					Assert::IsTrue(nanSi.IsActive(StandInKind::NonFiniteClosure),
						L"Zero-copy single injected NaN must engage StandInKind::NonFiniteClosure");

					TdV2Plane finOutY1, noA2eOutY1, nanOutY1, nanOutClean1, nanDelta1;
					bool anyBnd = false;
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tIsoOutYFin.tex, isoW, isoH, finOutY1));
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tIsoOutYNoA2e.tex, isoW, isoH, noA2eOutY1));
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tIsoOutYNan.tex, isoW, isoH, nanOutY1));
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tIsoOutCleanNan.tex, isoW, isoH, nanOutClean1));
					Assert::IsTrue(Detail::DownloadDeltaRG32F(ctx.gpu, tIsoDeltaNan.tex, isoW, isoH, nanDelta1, anyBnd));
					AssertAllFinitePlane(nanOutY1, L"Zero-copy single-NaN outputY must be 100% finite");
					AssertAllFinitePlane(nanOutClean1, L"Zero-copy single-NaN outputClean must be 100% finite");
					AssertAllFinitePlane(nanDelta1, L"Zero-copy single-NaN tdDelta must be 100% finite");
					AssertAllFiniteTdMaps(nanOut1.tdMaps, L"Zero-copy single-NaN tdMaps must be 100% finite");

					// Poisoned cell (0, 0) closes to exact tdDelta == 0.0 (outputY == receivedY bit-for-bit)!
					const ActiveRect poisonedCell{ 0, 0, 16, 16 };
					Assert::AreEqual(0.0, MaxAbsPlane(nanDelta1, poisonedCell),
						L"PROD-9.1: GPU poisoned cell (0,0) must hard-close to exact tdDelta == 0.0");
					Assert::AreEqual(0.0, MaxAbsDiffRect(nanOutY1, isoCur, poisonedCell),
						L"PROD-9.1: GPU poisoned cell (0,0) outputY must match receivedY bit-for-bit");

					// Distant cells strictly outside local Gaussian + 5x5 L-band pool support ([128..224)x[128..224)) MUST have exact 0.0 diff!
					const ActiveRect distantRect{ 128, 128, isoW, isoH };
					const double distantActiveDelta = MaxAbsDiffRect(finOutY1, isoCur, distantRect);
					const double a2eToggleDelta = MaxAbsDiffRect(finOutY1, noA2eOutY1, distantRect);
					Assert::IsTrue(distantActiveDelta > 0.5, L"Non-vacuity: distant cells must be actively repaired");
					Assert::IsTrue(a2eToggleDelta > 0.5,
						L"Non-vacuity: toggling A2e+EB OFF must change distant-cell GPU output by > 0.5 code");
					Assert::AreEqual(0.0, MaxAbsDiffRect(nanOutY1, finOutY1, distantRect),
						L"PROD-9.1: Single NaN cell MUST have exact 0.0 blast-radius spread on distant cells (A2e/EB/pool isolated)");

					// Frame seq + 1 (all finite inputs): carry state MUST NOT spread contamination to distant cells!
					GpuFrameOutput finOut2{}, nanOut2{};
					finOut2.outputYTex = tIsoOutYFin.tex;
					nanOut2.outputYTex = tIsoOutYNan.tex;
					Assert::IsTrue(guardFin.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, buildIsoIn(1314u, tIsoClean2.tex, tIsoClean2.tex), finOut2, nullptr, nullptr));
					Assert::IsTrue(guardNan.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, buildIsoIn(1314u, tIsoClean2.tex, tIsoClean2.tex), nanOut2, nullptr, nullptr));
					TdV2Plane finOutY2, nanOutY2;
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tIsoOutYFin.tex, isoW, isoH, finOutY2));
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tIsoOutYNan.tex, isoW, isoH, nanOutY2));
					AssertAllFinitePlane(nanOutY2, L"seq+1 outputY after NaN frame must be 100% finite");
					Assert::AreEqual(0.0, MaxAbsDiffRect(nanOutY2, finOutY2, distantRect),
						L"PROD-9.1: seq+1 GPU carry state MUST have exact 0.0 contamination on distant cells");
				}
			}

			// ---- Part D: Non-64x64 / Non-Multiple-of-16 Geometry (70x54, Pillarbox + Letterbox [8..62)x[4..50)) ----
			{
				const int w = 70, h = 54;
				const int cw = (w + 15) / 16; // 5 (right partial edge cell = 6 px)
				const int ch = (h + 15) / 16; // 4 (bottom partial edge cell = 6 px)
				const ActiveRect active{ 8, 4, 62, 50 };
				const double dx = 1.5, dy = 0.5;

				auto fillAllBars = [&](TdV2Plane& p, double barVal)
				{
					for (int y = 0; y < h; ++y)
						for (int x = 0; x < w; ++x)
							if (!active.Contains(x, y))
								p.at(x, y) = barVal;
				};

				const TdV2Plane mCur  = RenderScene(w, h, 1.0 * dx, 1.0 * dy);
				const TdV2Plane mPrev = RenderScene(w, h, 0.0, 0.0);
				const TdV2Plane mNext = RenderScene(w, h, 2.0 * dx, 2.0 * dy);
				TdV2Plane curRec  = AddCodingDamage(mCur,  8.0, 1341u, 0.25, active);
				TdV2Plane prevRef = AddCodingDamage(mPrev, 1.2, 1342u, 0.0,  active);
				TdV2Plane nextRef = AddCodingDamage(mNext, 1.2, 1343u, 0.0,  active);
				fillAllBars(curRec,  64.0);
				fillAllBars(prevRef, 185.0);
				fillAllBars(nextRef, 190.0);

				const CellMotionField prevMf = CellMotionField::Uniform(cw, ch, -dx, -dy, -dx, -dy, RegionMotionClass::Camera);
				const CellMotionField nextMf = CellMotionField::Uniform(cw, ch, +dx, +dy, +dx, +dy, RegionMotionClass::Camera);

				FrameProcessInput in70;
				in70.seq = 1340;
				in70.receivedY = curRec;
				in70.hasCleanSplit = true;
				in70.cleanY = curRec;
				in70.activeRect = active;
				in70.prevPeak = { &prevRef, &prevMf, false };
				in70.nextPeak = { &nextRef, &nextMf, false };
				in70.hasStepPrior = true;
				in70.estimatedStepDelta = 24.0;
				in70.zeroCoeffFraction = 0.35;

				// 1. Reference CPU vs GPU parity on 70x54 (both transformUnknown and 8x8 CELL)
				for (bool xform8x8 : { false, true })
				{
					in70.transformIdentified8x8 = xform8x8;
					Config cfgRef = MakePreset(Preset::Reference, Mode::On);
					cfgRef.enableLongAnchor = false;
					cfgRef.enableCarryForward = false;
					TdV2ReferenceEngine cpuEng(cfgRef);
					GpuEngineGuard gpuGuard(ctx.gpu, cfgRef);
					const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in70, nullptr);
					const GpuProcessResult gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in70, nullptr, nullptr);
					AssertCpuGpuFrameParity(cpuRes, gpuRes, curRec, curRec, active,
						xform8x8 ? "Geom70x54-8x8CELL" : "Geom70x54-Unknown");

					// Left & right pillarbox bars strictly bit-exact untouched!
					const ActiveRect leftBar{ 0, 0, active.x0, h };
					const ActiveRect rightBar{ active.x1, 0, w, h };
					Assert::AreEqual(0.0, MaxAbsDiffRect(gpuRes.outputY, curRec, leftBar), L"70x54 left pillarbox bar corrupted");
					Assert::AreEqual(0.0, MaxAbsDiffRect(gpuRes.outputY, curRec, rightBar), L"70x54 right pillarbox bar corrupted");
					Assert::AreEqual(0.0, MaxAbsPlane(gpuRes.tdDelta, leftBar), L"70x54 left pillarbox tdDelta non-zero");
					Assert::AreEqual(0.0, MaxAbsPlane(gpuRes.tdDelta, rightBar), L"70x54 right pillarbox tdDelta non-zero");
					Assert::IsTrue(MaxAbsDiffRect(gpuRes.outputY, curRec, active) > 2.0,
						L"70x54 active interior must receive genuine repair (> 2.0 codes)");
				}

				// 2. RealTime GPU with ScratchArena sized for 70x54: pillarbox bars remain bit-exact untouched!
				{
					in70.transformIdentified8x8 = false;
					const auto rtReqs70 = TdV2GpuEngine::ArenaRequests(ctx.gpu, w, h, 16, Preset::RealTime);
					VpSkeleton::PlTexBackend tb70(ctx.gpu);
					VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> rtArena70(tb70);
					Assert::IsTrue(rtArena70.Reserve(VpSkeleton::PlanArena(rtReqs70, VpSkeleton::Tier::T1)));
					Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
					cfgRt.enableLongAnchor = false;
					cfgRt.enableCarryForward = false;
					GpuEngineGuard rtGuard(ctx.gpu, cfgRt);
					rtArena70.BeginFrame();
					const GpuProcessResult rtRes = rtGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in70, &rtArena70, nullptr);
					Assert::IsTrue(rtRes.succeeded && !rtRes.scratchShort, L"70x54 RealTime ScratchArena GPU failed");
					Assert::AreEqual(0.0, MaxAbsDiffRect(rtRes.outputY, curRec, ActiveRect{ 0, 0, active.x0, h }),
						L"70x54 RealTime left pillarbox bar corrupted");
					Assert::AreEqual(0.0, MaxAbsDiffRect(rtRes.outputY, curRec, ActiveRect{ active.x1, 0, w, h }),
						L"70x54 RealTime right pillarbox bar corrupted");
					Assert::IsTrue(MaxAbsDiffRect(rtRes.outputY, curRec, active) > 2.0,
						L"70x54 RealTime active interior must receive genuine repair");
				}

				// 3. NEGATIVE CONTROL (Rule 3): Naive ungated whole-frame average corrupts BOTH pillarbox bars > 20 codes!
				const TdV2Plane nPrev = NaiveUngatedWarpWholeFrame(prevRef, -dx, -dy);
				const TdV2Plane nNext = NaiveUngatedWarpWholeFrame(nextRef, +dx, +dy);
				TdV2Plane naiveAvg(w, h, 0.0);
				for (size_t i = 0; i < naiveAvg.v.size(); ++i)
					naiveAvg.v[i] = (curRec.v[i] + nPrev.v[i] + nNext.v[i]) / 3.0;
				Assert::IsTrue(MaxAbsDiffRect(naiveAvg, curRec, ActiveRect{ 0, 0, active.x0, h }) > 20.0,
					L"Negative control: naive whole-frame avg must corrupt left pillarbox bar > 20 codes");
				Assert::IsTrue(MaxAbsDiffRect(naiveAvg, curRec, ActiveRect{ active.x1, 0, w, h }) > 20.0,
					L"Negative control: naive whole-frame avg must corrupt right pillarbox bar > 20 codes");
			}
			ctx.AssertCleanLog("GpuCutSeedZeroHygieneZeroCopyRefValidationSingleNanClosureAndNon16PillarboxGeometry");
		}

		// 14. (Split onto gemini/td-dither-split per Owner Ruling #2 & Fable audit M-5)

		// =========================================================================
		// 15. Round-2 M1/M2/M3 GPU==CPU Parity:
		//     (a) M1: prevPeak2 causal 2-past-peak parity + participation control
		//     (b) M1: explicit in.codecModelPb parity + null-Pb stand-in control
		//     (c) M2: mf.valid == 0 invalid-motion fallback & Pass-3B POCS skip
		//     (d) M3: ApplyTransformUnknownBound Parseval a2BandPeakSq sky banding
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuMatchesCpuOnPrevPeak2CodecModelPbInvalidMotionPocsSkipAndSkyBandingParsevalBound)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuMatchesCpuOnPrevPeak2CodecModelPbInvalidMotionPocsSkipAndSkyBandingParsevalBound)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();
			const int w = 64, h = 64;
			const int cw = w / 16, ch = h / 16;
			const ActiveRect full = ActiveRect::Full(w, h);

			// ---- Part A (M1a): in.prevPeak2 Causal 2-Past-Peak Parity (nextPeak == nullptr) ----
			{
				const double dx = 1.5, dy = 0.5;
				const TdV2Plane mPrev2 = RenderScene(w, h, 0.0, 0.0);
				const TdV2Plane mPrev1 = RenderScene(w, h, 1.0 * dx, 1.0 * dy);
				const TdV2Plane mCur   = RenderScene(w, h, 2.0 * dx, 2.0 * dy);

				// Give prevPeak2 crisp low noise (0.8) vs noisier prevPeak (5.0) and noisy cur (10.0)
				// so prevPeak2 genuinely dominates causal 2-past-peak fusion & serves as independent A1 partner!
				const TdV2Plane prev2Clean = AddCodingDamage(mPrev2, 0.8,  15001u, 0.0, full);
				const TdV2Plane prev1Clean = AddCodingDamage(mPrev1, 5.0,  15002u, 0.0, full);
				const TdV2Plane curClean   = AddCodingDamage(mCur,   10.0, 15003u, 0.0, full);

				const CellMotionField mfPrev1 = CellMotionField::Uniform(cw, ch, -dx, -dy, -dx, -dy, RegionMotionClass::Camera);
				const CellMotionField mfPrev2 = CellMotionField::Uniform(cw, ch, -2.0 * dx, -2.0 * dy, -2.0 * dx, -2.0 * dy, RegionMotionClass::Camera);

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;

				FrameProcessInput inBoth;
				inBoth.seq = 1501;
				inBoth.receivedY = curClean;
				inBoth.hasCleanSplit = true;
				inBoth.cleanY = curClean;
				inBoth.activeRect = full;
				inBoth.prevPeak  = { &prev1Clean, &mfPrev1, false };
				inBoth.nextPeak  = { nullptr, nullptr, false };
				inBoth.prevPeak2 = { &prev2Clean, &mfPrev2, false };
				inBoth.hasStepPrior = true;
				inBoth.estimatedStepDelta = 24.0;
				inBoth.deadZonePhi = kDeadZonePhiInter;
				inBoth.zeroCoeffFraction = 0.35;

				TdV2ReferenceEngine cpuEng(cfg);
				GpuEngineGuard gpuGuard(ctx.gpu, cfg);
				const FrameProcessResult cpuRes = cpuEng.ProcessFrame(inBoth, nullptr);
				const GpuProcessResult   gpuRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inBoth, nullptr, nullptr);
				Assert::AreEqual(static_cast<size_t>(2u), cpuRes.activeRefCount, L"M1a CPU must fuse 2 causal refs (prevPeak + prevPeak2)");
				Assert::AreEqual(static_cast<size_t>(2u), gpuRes.activeRefCount, L"M1a GPU must fuse 2 causal refs (prevPeak + prevPeak2)");
				AssertCpuGpuFrameParity(cpuRes, gpuRes, curClean, curClean, full, "M1a-PrevPeak2");

				// NEGATIVE CONTROL (prevPeak-only on exact same inputs): removing prevPeak2 diverges > 1.5 codes!
				FrameProcessInput inPrevOnly = inBoth;
				inPrevOnly.seq = 1502;
				inPrevOnly.prevPeak2 = { nullptr, nullptr, false };
				GpuEngineGuard gpuSingleGuard(ctx.gpu, cfg);
				const GpuProcessResult gpuPrevOnly = gpuSingleGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inPrevOnly, nullptr, nullptr);
				Assert::IsTrue(gpuPrevOnly.succeeded && gpuPrevOnly.activeRefCount == 1u);
				const double prev2Diff = MaxAbsDiffFull(gpuRes.outputY, gpuPrevOnly.outputY);
				Assert::IsTrue(prev2Diff > 1.5,
					FormatMsg("M1a negative control: prevPeak2 vs prevPeak-only GPU diff=%.3f <= 1.5 codes", prev2Diff).c_str());
			}

			// ---- Part B (M1b): Explicit in.codecModelPb Parity (transformIdentified8x8=true, ResidualMode::Strict) ----
			{
				const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				const TdV2Plane master = RenderScene(w, h, 0.0, 0.0);
				const TdV2Plane curNoisy = AddCodingDamage(master, 9.0, 15101u, 0.0, full);
				const TdV2Plane refPrev  = AddCodingDamage(master, 1.0, 15102u, 0.0, full);
				const TdV2Plane refNext  = AddCodingDamage(master, 1.0, 15103u, 0.0, full);

				// Explicit Field B prediction P_B distinctly offset (+48 codes) from prevPeak so sent DCT coefficients differ!
				TdV2Plane explicitPb = master;
				for (double& v : explicitPb.v) v += 48.0;

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.residualMode = ResidualMode::Strict;
				cfg.cellProjIterations = 2;
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;

				FrameProcessInput inPb;
				inPb.seq = 1510;
				inPb.receivedY = curNoisy;
				inPb.hasCleanSplit = true;
				inPb.cleanY = curNoisy;
				inPb.activeRect = full;
				inPb.prevPeak = { &refPrev, &stillMf, false };
				inPb.nextPeak = { &refNext, &stillMf, false };
				inPb.codecModelPb = &explicitPb;
				inPb.hasStepPrior = true;
				inPb.estimatedStepDelta = 24.0;
				inPb.deadZonePhi = kDeadZonePhiInter;
				inPb.zeroCoeffFraction = 0.35;
				inPb.transformIdentified8x8 = true;

				TdV2ReferenceEngine cpuPbEng(cfg);
				GpuEngineGuard gpuPbGuard(ctx.gpu, cfg);
				StandInRegistry cpuPbSi, gpuPbSi;
				const FrameProcessResult cpuPb = cpuPbEng.ProcessFrame(inPb, &cpuPbSi);
				const GpuProcessResult   gpuPb = gpuPbGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inPb, nullptr, &gpuPbSi);
				AssertCpuGpuFrameParity(cpuPb, gpuPb, curNoisy, curNoisy, full, "M1b-ExplicitPb");
				Assert::IsFalse(cpuPbSi.IsActive(StandInKind::CodecModelPbStandIn),
					L"M1b: CPU with explicit codecModelPb must NOT engage CodecModelPbStandIn");
				Assert::IsFalse(gpuPbSi.IsActive(StandInKind::CodecModelPbStandIn),
					L"M1b: GPU with explicit codecModelPb must NOT engage CodecModelPbStandIn");

				// SAME-INPUT NEGATIVE CONTROL (in.codecModelPb = nullptr): engages CodecModelPbStandIn & alters output!
				FrameProcessInput inNullPb = inPb;
				inNullPb.seq = 1511;
				inNullPb.codecModelPb = nullptr;
				TdV2ReferenceEngine cpuNullEng(cfg);
				GpuEngineGuard gpuNullGuard(ctx.gpu, cfg);
				StandInRegistry cpuNullSi, gpuNullSi;
				const FrameProcessResult cpuNull = cpuNullEng.ProcessFrame(inNullPb, &cpuNullSi);
				const GpuProcessResult   gpuNull = gpuNullGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inNullPb, nullptr, &gpuNullSi);
				AssertCpuGpuFrameParity(cpuNull, gpuNull, curNoisy, curNoisy, full, "M1b-NullPb");
				Assert::IsTrue(cpuNullSi.IsActive(StandInKind::CodecModelPbStandIn),
					L"M1b negative control: CPU with null codecModelPb MUST engage CodecModelPbStandIn");
				Assert::IsTrue(gpuNullSi.IsActive(StandInKind::CodecModelPbStandIn),
					L"M1b negative control: GPU with null codecModelPb MUST engage CodecModelPbStandIn");
				const double pbVsNullDiff = MaxAbsDiffFull(gpuPb.outputY, gpuNull.outputY);
				Assert::IsTrue(pbVsNullDiff > 1.0,
					FormatMsg("M1b negative control: explicit codecModelPb vs null Pb diff=%.3f <= 1.0 code", pbVsNullDiff).c_str());
			}

			// ---- Part C (M2): Luma mf.valid == 0 (Bogus vx=8, vy=8 in [16,32)^2) + Pass-3B POCS Skip Parity ----
			{
				const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				CellMotionField badPrevMf = stillMf;
				const size_t invalidCell = 1u * static_cast<size_t>(cw) + 1u; // [16, 32)^2
				badPrevMf.valid[invalidCell] = 0u;
				badPrevMf.vx[invalidCell] = 8.0;
				badPrevMf.vy[invalidCell] = 8.0;

				const TdV2Plane master = RenderScene(w, h, 0.0, 0.0);
				const TdV2Plane curNoisy = AddCodingDamage(master, 9.0, 15201u, 0.0, full);
				const TdV2Plane refPrev  = AddCodingDamage(master, 1.0, 15202u, 0.0, full);
				const TdV2Plane refNext  = AddCodingDamage(master, 1.0, 15203u, 0.0, full);

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.residualMode = ResidualMode::Strict;
				cfg.cellProjIterations = 2;
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;

				FrameProcessInput inM2;
				inM2.seq = 1520;
				inM2.receivedY = curNoisy;
				inM2.hasCleanSplit = true;
				inM2.cleanY = curNoisy;
				inM2.activeRect = full;
				inM2.prevPeak = { &refPrev, &badPrevMf, false };
				inM2.nextPeak = { &refNext, &stillMf, false };
				inM2.hasStepPrior = true;
				inM2.estimatedStepDelta = 24.0;
				inM2.deadZonePhi = kDeadZonePhiInter;
				inM2.zeroCoeffFraction = 0.35;
				inM2.transformIdentified8x8 = true;

				TdV2ReferenceEngine cpuM2Eng(cfg);
				GpuEngineGuard gpuM2Guard(ctx.gpu, cfg);
				const FrameProcessResult cpuM2 = cpuM2Eng.ProcessFrame(inM2, nullptr);
				const GpuProcessResult   gpuM2 = gpuM2Guard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inM2, nullptr, nullptr);
				AssertCpuGpuFrameParity(cpuM2, gpuM2, curNoisy, curNoisy, full, "M2-InvalidMotionPocsSkip");

				// Explicit check inside [16, 32)^2 (bogus vector cell) + valid-motion negative control!
				const ActiveRect invRect{ 16, 16, 32, 32 };
				Assert::IsTrue(MaxAbsDiffRect(gpuM2.outputY, cpuM2.outputY, invRect) <= kGpuCpuParityTol,
					L"M2: GPU vs CPU mismatch > 1e-3 inside mf.valid==0 cell [16,32)^2");

				FrameProcessInput inValidM2 = inM2;
				inValidM2.seq = 1521;
				inValidM2.prevPeak = { &refPrev, &stillMf, false };
				GpuEngineGuard gpuValGuard(ctx.gpu, cfg);
				const GpuProcessResult gpuVal = gpuValGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inValidM2, nullptr, nullptr);
				Assert::IsTrue(gpuVal.succeeded);
				Assert::IsTrue(MaxAbsDiffRect(gpuM2.outputY, gpuVal.outputY, invRect) > 0.5,
					L"M2 negative control: valid motion vs mf.valid==0 must produce distinct output inside [16,32)^2");
			}

			// ---- Part D (M3): Luma ApplyTransformUnknownBound Parseval a2BandPeakSq on 8-Code Sky Banding Step ----
			{
				const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				TdV2Plane skyMaster(w, h, 0.0);
				TdV2Plane skyBanded(w, h, 0.0);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						// Wide smooth sky gradient (slope 0.25 code/px -> 32-px wide 8-code banding step, ~89% energy in Band L,
						// up to +/-4 codes) so the old white-noise L bound (~1.14 codes) would severely over-clip it!
						const double v = 320.0 + 0.25 * static_cast<double>(x);
						skyMaster.at(x, y) = v;
						skyBanded.at(x, y) = std::floor(v / 8.0 + 0.5) * 8.0;
					}
				}

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;

				FrameProcessInput inSky;
				inSky.seq = 1530;
				inSky.receivedY = skyBanded;
				inSky.hasCleanSplit = true;
				inSky.cleanY = skyBanded;
				inSky.activeRect = full;
				inSky.prevPeak = { &skyMaster, &stillMf, false };
				inSky.nextPeak = { &skyMaster, &stillMf, false };
				inSky.hasStepPrior = true;
				inSky.estimatedStepDelta = 8.0;
				inSky.deadZonePhi = 0.5;
				inSky.zeroCoeffFraction = 0.0;
				inSky.transformIdentified8x8 = false;

				TdV2ReferenceEngine cpuSkyEng(cfg);
				GpuEngineGuard gpuSkyGuard(ctx.gpu, cfg);
				const FrameProcessResult cpuSky = cpuSkyEng.ProcessFrame(inSky, nullptr);
				const GpuProcessResult   gpuSky = gpuSkyGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inSky, nullptr, nullptr);
				AssertCpuGpuFrameParity(cpuSky, gpuSky, skyBanded, skyBanded, full, "M3-SkyBandingParseval");

				const double peakSkyDelta = MaxAbsPlane(gpuSky.tdDelta, full);
				Assert::IsTrue(peakSkyDelta > 1.5,
					FormatMsg("M3: 8-code sky banding delta=%.3f <= 1.5 (over-clipped by old white-noise L bound?)",
						peakSkyDelta).c_str());

				// NEGATIVE CONTROL (old white-noise L-band bound): compute old 3*sqrt(totalVar * gains.low) (~1.14 codes)
				// and verify Parseval a2BandPeakSq[0]=1.0 genuinely lifts coherent L-band sky repair well past it!
				const RoundingCellStats skyA2 = ComputeRoundingCellStats(8.0, 0.5, 0.0);
				const BandWhiteNoiseGains skyGains = ComputeBandWhiteNoiseGains();
				const double oldWhiteNoiseLBound = kPixelBoundSigma * std::sqrt(skyA2.totalVar * skyGains.low);
				Assert::IsTrue(oldWhiteNoiseLBound < 1.25 && peakSkyDelta > oldWhiteNoiseLBound + 0.5,
					FormatMsg("M3 negative control: peakSkyDelta=%.3f did not clear old white-noise L bound=%.3f + 0.5",
						peakSkyDelta, oldWhiteNoiseLBound).c_str());
			}
			ctx.AssertCleanLog("GpuMatchesCpuOnPrevPeak2CodecModelPbInvalidMotionPocsSkipAndSkyBandingParsevalBound");
		}

		// =========================================================================
		// 16. Item #6 Red-First:
		//     (a) Zero-copy (!readbackCellDiagnostics) StandInRegistry telemetry:
		//         GrainGuardW4c, SingleRefA1ToA2Fallback, and non-8-aligned
		//         TransformUnknownBound remainder strips
		//     (b) H-VRAM: MakeVramUser persistent-only accounting (ZERO scratch
		//         arena double-counting with kUserScratchArenaExtra)
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(ZeroCopyTelemetryStandInsAndPersistentOnlyVramUserNoDoubleCount)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ZeroCopyTelemetryStandInsAndPersistentOnlyVramUserNoDoubleCount)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

			// -------------------------------------------------------------------------
			// Sub-case A: !readbackCellDiagnostics zero-copy StandInRegistry telemetry
			// -------------------------------------------------------------------------
			{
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

				const int w = 64;
				const int h = 64;
				const int cw = w / 16;
				const int ch = h / 16;
				const ActiveRect full = ActiveRect::Full(w, h);

				const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
				const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
				const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
				const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, kTdMapsTexFormat);
				Assert::IsNotNull(fmtR32, L"R32F unsupported on WARP");
				Assert::IsNotNull(fmtRG32, L"RG32F unsupported on WARP");
				Assert::IsNotNull(fmtRGBA32, L"RGBA32F unsupported on WARP");
				Assert::IsNotNull(fmtTdMaps, L"kTdMapsTexFormat unsupported on WARP");

				OwnedTex inRecTex(ctx.gpu), inCleanTex(ctx.gpu), inPrevTex(ctx.gpu), inNextTex(ctx.gpu);
				OwnedTex outYTex(ctx.gpu), outCleanTex(ctx.gpu), outDeltaTex(ctx.gpu);
				OwnedTex outMapsTex(ctx.gpu), outDiagTex(ctx.gpu), outGuardTex(ctx.gpu), outWarpDiagTex(ctx.gpu);

				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inRecTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inCleanTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inPrevTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inNextTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCleanTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDeltaTex.tex, w, h, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outMapsTex.tex, cw, 3 * ch, fmtTdMaps, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDiagTex.tex, cw, ch, fmtRGBA32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outGuardTex.tex, cw, ch, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outWarpDiagTex.tex, cw, ch, fmtRG32, true, true, false, true));

				const TdV2Plane master = RenderScene(w, h, 0.0, 0.0);
				const TdV2Plane curClean = AddCodingDamage(master, 8.0, 16001u, 0.0, full);
				const TdV2Plane prevClean = AddCodingDamage(master, 1.5, 16002u, 0.0, full);
				const TdV2Plane nextClean = AddCodingDamage(master, 1.5, 16003u, 0.0, full);

				// Include genuine ownGrain + retainedGrainVar so Layer-4 TdGuardPort evaluates every active cell.
				TdV2Plane receivedY = curClean;
				std::mt19937 gRng(16004u);
				std::normal_distribution<double> gDist(0.0, 2.0);
				for (double& v : receivedY.v)
					v += gDist(gRng);
				const std::vector<double> retainedGrainVar(static_cast<size_t>(cw * ch), 16.0);
				const CellMotionField stillMf = CellMotionField::Uniform(
					cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inRecTex.tex, receivedY));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inCleanTex.tex, curClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inPrevTex.tex, prevClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inNextTex.tex, nextClean));

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;
				Assert::AreEqual(static_cast<int>(VarianceEstimator::A3_ConservativeMin), static_cast<int>(cfg.estimator),
					L"Default Reference preset must use A3_ConservativeMin");

				auto makeBaseOut = [&](bool readbackDiag) -> GpuFrameOutput
				{
					GpuFrameOutput o;
					o.outputYTex = outYTex.tex;
					o.outputCleanTex = outCleanTex.tex;
					o.tdDeltaTex = outDeltaTex.tex;
					o.tdMapsTex = outMapsTex.tex;
					o.diagFlagsTex = outDiagTex.tex;
					o.guardCellTex = outGuardTex.tex;
					o.warpDiagTex = outWarpDiagTex.tex;
					o.readbackCellDiagnostics = readbackDiag;
					return o;
				};

				// ---- A1: Single-ref active frame (prevPeak != null, nextPeak == null, carry inactive, A3 default) ----
				{
					GpuFrameInput inSingle;
					inSingle.seq = 1601;
					inSingle.w = w;
					inSingle.h = h;
					inSingle.receivedYTex = inRecTex.tex;
					inSingle.cleanYTex = inCleanTex.tex;
					inSingle.hasCleanSplit = true;
					inSingle.activeRect = full;
					inSingle.prevPeak = { inPrevTex.tex, &stillMf, false };
					inSingle.nextPeak = { nullptr, nullptr, false };
					inSingle.retainedGrainVar = retainedGrainVar;
					inSingle.hasStepPrior = true;
					inSingle.estimatedStepDelta = 24.0;
					inSingle.deadZonePhi = kDeadZonePhiInter;
					inSingle.zeroCoeffFraction = 0.35;
					inSingle.transformIdentified8x8 = false;

					GpuEngineGuard zcGuard(ctx.gpu, cfg);
					GpuFrameOutput zcOut = makeBaseOut(/*readbackDiag=*/false);
					StandInRegistry siZc;
					Assert::IsTrue(zcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, inSingle, zcOut, nullptr, &siZc),
						L"A1 zero-copy single-ref ProcessFrameGpu failed");
					Assert::IsTrue(zcOut.succeeded && !zcOut.carryUsed, L"A1 zero-copy single-ref must succeed without carry");
					Assert::AreEqual(static_cast<size_t>(1u), zcOut.activeRefCount, L"A1 must fuse exactly 1 reference");
					Assert::IsTrue(zcOut.tdMaps.empty(), L"Zero-copy (!readbackCellDiagnostics) must skip CPU tdMaps readback");

					Assert::IsTrue(siZc.IsActive(StandInKind::GrainGuardW4c),
						L"A1 zero-copy (!readbackCellDiagnostics) MUST visibly engage StandInKind::GrainGuardW4c");
					Assert::IsTrue(siZc.IsActive(StandInKind::SingleRefA1ToA2Fallback),
						L"A1 zero-copy single-ref A3 MUST visibly engage StandInKind::SingleRefA1ToA2Fallback");
					Assert::IsTrue(siZc.IsActive(StandInKind::TransformUnknownBound),
						L"A1 zero-copy with transformIdentified8x8=false must engage StandInKind::TransformUnknownBound");

					// Parity check with readbackCellDiagnostics = true on exact same input: confirms GPU genuinely evaluated both!
					GpuEngineGuard rbGuard(ctx.gpu, cfg);
					GpuFrameOutput rbOut = makeBaseOut(/*readbackDiag=*/true);
					StandInRegistry siRb;
					Assert::IsTrue(rbGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, inSingle, rbOut, nullptr, &siRb));
					Assert::IsTrue(rbOut.singleRefA2Cells > 0u, L"A1 readback parity: GPU must report singleRefA2Cells > 0");
					Assert::IsTrue(siRb.IsActive(StandInKind::GrainGuardW4c), L"A1 readback parity: GrainGuardW4c active");
					Assert::IsTrue(siRb.IsActive(StandInKind::SingleRefA1ToA2Fallback), L"A1 readback parity: SingleRefA1ToA2Fallback active");

					// MANDATORY NEGATIVE CONTROL (Rule 3): Dual-ref (prevPeak + nextPeak) on the EXACT SAME frame
					// with readbackCellDiagnostics = false MUST NOT falsely engage SingleRefA1ToA2Fallback!
					GpuFrameInput inDual = inSingle;
					inDual.seq = 1602;
					inDual.nextPeak = { inNextTex.tex, &stillMf, false };
					GpuEngineGuard dualGuard(ctx.gpu, cfg);
					GpuFrameOutput dualOut = makeBaseOut(/*readbackDiag=*/false);
					StandInRegistry siDual;
					Assert::IsTrue(dualGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, inDual, dualOut, nullptr, &siDual));
					Assert::AreEqual(static_cast<size_t>(2u), dualOut.activeRefCount, L"A1 negative control must fuse 2 refs");
					Assert::IsTrue(siDual.IsActive(StandInKind::GrainGuardW4c),
						L"A1 negative control dual-ref must still engage GrainGuardW4c");
					Assert::IsFalse(siDual.IsActive(StandInKind::SingleRefA1ToA2Fallback),
						L"A1 negative control: dual-ref zero-copy must NOT engage SingleRefA1ToA2Fallback");
				}

				// ---- A2: Non-8-aligned active rect ({2, 2, 62, 62} on 64x64) with transformIdentified8x8 = true ----
				{
					GpuFrameInput inNon8;
					inNon8.seq = 1610;
					inNon8.w = w;
					inNon8.h = h;
					inNon8.receivedYTex = inRecTex.tex;
					inNon8.cleanYTex = inCleanTex.tex;
					inNon8.hasCleanSplit = true;
					inNon8.activeRect = ActiveRect{ 2, 2, 62, 62 }; // Interior 8x8 = [8,56)^2; non-empty remainder strips!
					inNon8.prevPeak = { inPrevTex.tex, &stillMf, false };
					inNon8.nextPeak = { inNextTex.tex, &stillMf, false };
					inNon8.retainedGrainVar = retainedGrainVar;
					inNon8.hasStepPrior = true;
					inNon8.estimatedStepDelta = 24.0;
					inNon8.deadZonePhi = kDeadZonePhiInter;
					inNon8.zeroCoeffFraction = 0.35;
					inNon8.transformIdentified8x8 = true;

					GpuEngineGuard zcNon8Guard(ctx.gpu, cfg);
					GpuFrameOutput zcNon8Out = makeBaseOut(/*readbackDiag=*/false);
					StandInRegistry siNon8;
					Assert::IsTrue(zcNon8Guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, inNon8, zcNon8Out, nullptr, &siNon8),
						L"A2 zero-copy non-8-aligned ProcessFrameGpu failed");
					Assert::IsTrue(zcNon8Out.succeeded && zcNon8Out.tdMaps.empty());
					Assert::IsTrue(siNon8.IsActive(StandInKind::TransformUnknownBound),
						L"A2 zero-copy non-8-aligned {2,2,62,62} with transformIdentified8x8=true MUST engage TransformUnknownBound for remainder strips");
					Assert::IsTrue(siNon8.IsActive(StandInKind::GrainGuardW4c),
						L"A2 zero-copy must engage GrainGuardW4c");
					Assert::IsTrue(siNon8.IsActive(StandInKind::CodecModelPbStandIn),
						L"A2 zero-copy with null codecModelPbTex must engage CodecModelPbStandIn");

					// Parity check with readbackCellDiagnostics = true on exact same {2, 2, 62, 62} input:
					GpuEngineGuard rbNon8Guard(ctx.gpu, cfg);
					GpuFrameOutput rbNon8Out = makeBaseOut(/*readbackDiag=*/true);
					StandInRegistry siRbNon8;
					Assert::IsTrue(rbNon8Guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, inNon8, rbNon8Out, nullptr, &siRbNon8));
					Assert::IsTrue(siRbNon8.IsActive(StandInKind::TransformUnknownBound),
						L"A2 readback parity: {2,2,62,62} remainder strips genuinely engaged TransformUnknownBound on GPU");

					// MANDATORY NEGATIVE CONTROL (Rule 3): Exact same frame with 8-aligned activeRect {8, 8, 56, 56}
					// (ZERO remainder strips) and readbackCellDiagnostics = false MUST NOT engage TransformUnknownBound!
					GpuFrameInput inAligned = inNon8;
					inAligned.seq = 1611;
					inAligned.activeRect = ActiveRect{ 8, 8, 56, 56 };
					inAligned.codecModelPbTex = inPrevTex.tex;
					GpuEngineGuard alGuard(ctx.gpu, cfg);
					GpuFrameOutput alOut = makeBaseOut(/*readbackDiag=*/false);
					StandInRegistry siAligned;
					Assert::IsTrue(alGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, inAligned, alOut, nullptr, &siAligned));
					Assert::IsTrue(alOut.succeeded);
					Assert::IsFalse(siAligned.IsActive(StandInKind::TransformUnknownBound),
						L"A2 negative control: 8-aligned {8,8,56,56} with transformIdentified8x8=true must NOT engage TransformUnknownBound");
				}
			}

			// -------------------------------------------------------------------------
			// Sub-case B (H-VRAM): MakeVramUser persistent-only accounting — ZERO
			//                      scratch arena double-counting with kUserScratchArenaExtra
			// -------------------------------------------------------------------------
			{
				const int w4k = 3840;
				const int h4k = 2160;
				const int cellPx = 16;

				auto sumArenaRequestBytes = [](const std::vector<VpSkeleton::ArenaRequest>& reqs) -> uint64_t
				{
					uint64_t sum = 0;
					for (const VpSkeleton::ArenaRequest& r : reqs)
					{
						sum += static_cast<uint64_t>(VpSkeleton::BytesPerTexel(r.shape.fmt)) *
						       static_cast<uint64_t>(r.shape.w) *
						       static_cast<uint64_t>(r.shape.h) *
						       static_cast<uint64_t>(r.count);
					}
					return sum;
				};

				for (Preset preset : { Preset::Reference, Preset::RealTime })
				{
					const char* tag = (preset == Preset::Reference) ? "Preset::Reference" : "Preset::RealTime";

					const std::vector<VpSkeleton::ArenaRequest> reqs =
						TdV2GpuEngine::ArenaRequests(ctx.gpu, w4k, h4k, cellPx, preset);
					Assert::IsFalse(reqs.empty(), FormatTagMsg(tag, "ArenaRequests(4K) must be non-empty").c_str());

					const uint64_t arenaReqBytes = sumArenaRequestBytes(reqs);
					Assert::IsTrue(arenaReqBytes > 0u, FormatTagMsg(tag, "arenaReqBytes must be > 0").c_str());
					const VpSkeleton::ArenaPlan planT1 = VpSkeleton::PlanArena(reqs, VpSkeleton::Tier::T1);
					Assert::AreEqual(arenaReqBytes, planT1.bytes,
						FormatTagMsg(tag, "PlanArena(T1).bytes must equal summed ArenaRequests bytes").c_str());

					const VpSkeleton::VramUser vUser = TdV2GpuEngine::MakeVramUser(w4k, h4k, cellPx, preset);
					const uint64_t total = TdV2GpuEngine::EstimatedVramBytes(w4k, h4k, cellPx, preset);

					Assert::AreEqual(static_cast<int>(VpSkeleton::kUserTemporalDetail), static_cast<int>(vUser.id),
						FormatTagMsg(tag, "MakeVramUser id must be kUserTemporalDetail").c_str());
					Assert::AreEqual(static_cast<int>(VpSkeleton::Tier::T1), static_cast<int>(vUser.tier),
						FormatTagMsg(tag, "MakeVramUser tier must be Tier::T1").c_str());
					Assert::IsTrue(vUser.levels.size() >= 2u, FormatTagMsg(tag, "MakeVramUser must declare full + shed-to-0").c_str());
					Assert::AreEqual(static_cast<uint64_t>(0u), vUser.levels.back(),
						FormatTagMsg(tag, "MakeVramUser final shed level must be 0").c_str());

					Assert::IsTrue(vUser.levels[0] > 0u && vUser.levels[0] < total,
						FormatTagMsg(tag, "MakeVramUser levels[0] (%.0f B) must be strictly persistent-only (< total %.0f B)",
							static_cast<double>(vUser.levels[0]), static_cast<double>(total)).c_str());
					Assert::AreEqual(total, vUser.levels[0] + arenaReqBytes,
						FormatTagMsg(tag, "MakeVramUser.levels[0] + arenaReqBytes (%.0f B) must equal EstimatedVramBytes (%.0f B) with ZERO double-count",
							static_cast<double>(vUser.levels[0] + arenaReqBytes), static_cast<double>(total)).c_str());

					// MANDATORY BEHAVIORAL NEGATIVE CONTROL (Rule 3) via real VpSkeleton::PlanVram:
					// Budget equals the exact 4K working set `total` (+ 4 KiB ceil margin, << arenaReqBytes):
					//   - Protected persistent-only MakeVramUser + ScratchArenaExtraUser fits 100% (0 steps, 0 sheds)!
					//   - Naive double-counting VramUser (levels[0] == total, pre-fix bug!) + ScratchArenaExtraUser
					//     on the EXACT SAME GovernorInput exceeds budget by arenaReqBytes and forces false shedding!
					const VpSkeleton::VramUser arenaExtra = VpSkeleton::ScratchArenaExtraUser(reqs);
					Assert::AreEqual(arenaReqBytes, arenaExtra.levels[0],
						FormatTagMsg(tag, "ScratchArenaExtraUser levels[0] must equal arenaReqBytes").c_str());

					VpSkeleton::GovernorInput govIn;
					govIn.headroom = VpSkeleton::kHeadroomStart;
					govIn.ownUsageBytes = 0;
					govIn.card.vramUsageBytes = 0;
					govIn.card.vramBudgetBytes =
						static_cast<uint64_t>(std::ceil(static_cast<double>(total) / VpSkeleton::kHeadroomStart)) + 4096u;
					govIn.users.push_back(vUser);
					govIn.users.push_back(arenaExtra);

					const VpSkeleton::GovernorPlan goodPlan = VpSkeleton::PlanVram(govIn);
					Assert::IsTrue(goodPlan.fits, FormatTagMsg(tag, "Persistent-only MakeVramUser + ScratchArenaExtra must fit in exact working-set budget").c_str());
					Assert::AreEqual(0u, goodPlan.steps, FormatTagMsg(tag, "Persistent-only MakeVramUser must take 0 shed steps").c_str());
					Assert::AreEqual(total, goodPlan.totalBytes, FormatTagMsg(tag, "Governor totalBytes must equal exact EstimatedVramBytes").c_str());
					const VpSkeleton::UserGrant* goodTd = goodPlan.Find(VpSkeleton::kUserTemporalDetail);
					const VpSkeleton::UserGrant* goodArena = goodPlan.Find(VpSkeleton::kUserScratchArenaExtra);
					Assert::IsNotNull(goodTd);
					Assert::IsNotNull(goodArena);
					Assert::IsFalse(goodTd->reduced || goodTd->shed, FormatTagMsg(tag, "TD user must keep full level 0").c_str());
					Assert::IsFalse(goodArena->reduced || goodArena->shed, FormatTagMsg(tag, "ScratchArenaExtra must keep full level 0").c_str());

					VpSkeleton::GovernorInput naiveGovIn = govIn;
					naiveGovIn.users[0].levels[0] = total; // Pre-fix double-count bug: includes scratch arena inside MakeVramUser!
					const VpSkeleton::GovernorPlan naivePlan = VpSkeleton::PlanVram(naiveGovIn);
					const VpSkeleton::UserGrant* naiveTd = naivePlan.Find(VpSkeleton::kUserTemporalDetail);
					const VpSkeleton::UserGrant* naiveArena = naivePlan.Find(VpSkeleton::kUserScratchArenaExtra);
					Assert::IsNotNull(naiveTd);
					Assert::IsNotNull(naiveArena);
					Assert::IsTrue(naivePlan.steps >= 1u && (naiveTd->shed || naiveArena->shed),
						FormatTagMsg(tag, "Negative control: double-counting MakeVramUser on exact same budget MUST force false governor shedding (steps=%.0f)",
							static_cast<double>(naivePlan.steps)).c_str());
				}
			}
			ctx.AssertCleanLog("ZeroCopyTelemetryStandInsAndPersistentOnlyVramUserNoDoubleCount");
		}

		// =========================================================================
		// 14. Opus Repeat Audit MED-1: Actual Allocated Persistent Textures Must Be
		//     Covered by EstimatedPersistentVramBytes on Real D3D11 WARP
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(OpusMed1ActualAllocatedPersistentTexturesCoveredByVramEstimate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OpusMed1ActualAllocatedPersistentTexturesCoveredByVramEstimate)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();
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

			const int w = 64;
			const int h = 64;
			const int cellPx = 16;
			const int cw = w / cellPx; // 4
			const int ch = h / cellPx; // 4
			const uint64_t cells = static_cast<uint64_t>(cw) * static_cast<uint64_t>(ch); // 16
			const ActiveRect full = ActiveRect::Full(w, h);

			const TdV2Plane master = RenderScene(w, h, 0.0, 0.0);
			const TdV2Plane curClean = AddCodingDamage(master, 8.0, 17101u, 0.0, full);
			const TdV2Plane prevClean = AddCodingDamage(master, 1.5, 17102u, 0.0, full);
			const TdV2Plane nextClean = AddCodingDamage(master, 1.5, 17103u, 0.0, full);
			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			// Non-empty 16-cell faceMask with masked cells so inFaceMaskTex_ is genuinely allocated on WARP.
			std::vector<uint8_t> faceMask(static_cast<size_t>(cells), 0u);
			faceMask[0] = 1u;
			faceMask[5] = 1u;
			const std::vector<double> retainedGrainVar(static_cast<size_t>(cells), 12.0);

			FrameProcessInput in;
			in.seq = 1710;
			in.receivedY = curClean;
			in.hasCleanSplit = true;
			in.cleanY = curClean;
			in.activeRect = full;
			in.prevPeak = { &prevClean, &stillMf, false };
			in.nextPeak = { &nextClean, &stillMf, false };
			in.retainedGrainVar = retainedGrainVar;
			in.codecModelPb = &master; // Non-null 64x64 plane -> allocates inCodecModelPbTex_ on WARP!
			in.faceMask = &faceMask;   // Non-empty masked cells -> allocates inFaceMaskTex_ on WARP!
			in.hasStepPrior = true;
			in.estimatedStepDelta = 24.0;
			in.deadZonePhi = kDeadZonePhiInter;
			in.zeroCoeffFraction = 0.35;
			in.transformIdentified8x8 = true;

			// ---- Part A: Preset::Reference live pl_tex byte introspection (luma + full-res YUV/RGB chroma + Release) ----
			Config cfgRef = MakePreset(Preset::Reference, Mode::On);
			cfgRef.enableCarryForward = true;
			GpuEngineGuard guard(ctx.gpu, cfgRef);
			StandInRegistry reg;
			Assert::AreEqual(static_cast<uint64_t>(0u), guard.engine.AllocatedPersistentVramBytes(),
				L"Fresh TdV2GpuEngine must start with 0 allocated persistent VRAM bytes");

			const GpuProcessResult res = guard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, &reg);
			Assert::IsTrue(res.succeeded, L"MED-1 Reference ProcessFrame on WARP must succeed");
			Assert::AreEqual(static_cast<size_t>(2u), res.faceMaskedCells,
				L"MED-1 WARP run must genuinely upload & apply inFaceMaskTex_ (2 masked cells)");
			Assert::IsTrue(guard.engine.HasCarry(),
				L"MED-1 WARP run must genuinely allocate persistent carryCleanTex_");

			const uint64_t liveRefLumaBytes = guard.engine.AllocatedPersistentLumaVramBytes();
			const uint64_t estRefLumaBytes =
				TdV2GpuEngine::EstimatedPersistentVramBytes(w, h, cellPx, Preset::Reference);
			Assert::IsTrue(liveRefLumaBytes > 0u, L"Live Reference luma persistent VRAM bytes must be > 0");
			Assert::AreEqual(estRefLumaBytes, liveRefLumaBytes,
				FormatMsg("Opus MED-1: live AllocatedPersistentLumaVramBytes (%.0f B) must exactly match EstimatedPersistentVramBytes(Reference) (%.0f B)",
					static_cast<double>(liveRefLumaBytes), static_cast<double>(estRefLumaBytes)).c_str());
			Assert::AreEqual(static_cast<uint64_t>(0u), guard.engine.AllocatedPersistentChromaVramBytes(),
				L"Chroma persistent VRAM bytes must be 0 before ApplyChromaDeltaGpu");

			// Execute ApplyChromaDeltaGpu on BOTH YUV 4:4:4 and RGB 4:4:4 paths at full w x h
			// so all 6 persistent chroma pl_tex members are genuinely allocated at w x h on WARP.
			const TdV2Plane codedDeltaCb(w, h, +4.0);
			const TdV2Plane codedDeltaCr(w, h, -3.0);

			ChromaGpuApplyInput yuvIn;
			yuvIn.lumaW = w;
			yuvIn.lumaH = h;
			yuvIn.deliveredFormat = DeliveredChromaFormat::Yuv444;
			yuvIn.codedSubsampling = ChromaSubsampling::Yuv444;
			yuvIn.siting = SitingSpec::Left();
			yuvIn.activeRect = full;
			yuvIn.deliveredCb = TdV2Plane(w, h, 512.0);
			yuvIn.deliveredCr = TdV2Plane(w, h, 512.0);
			yuvIn.codedDeltaCb = codedDeltaCb;
			yuvIn.codedDeltaCr = codedDeltaCr;
			const ChromaGpuApplyResult yuvRes = guard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, yuvIn, &reg);
			Assert::IsTrue(yuvRes.succeeded && yuvRes.dispatchCount == 1,
				L"MED-1 ApplyChromaDeltaGpu YUV 4:4:4 path must allocate chroma textures and dispatch on WARP");

			ChromaGpuApplyInput rgbIn;
			rgbIn.lumaW = w;
			rgbIn.lumaH = h;
			rgbIn.deliveredFormat = DeliveredChromaFormat::Rgb444;
			rgbIn.codedSubsampling = ChromaSubsampling::Yuv444;
			rgbIn.siting = SitingSpec::Left();
			rgbIn.activeRect = full;
			rgbIn.deliveredR = TdV2Plane(w, h, 500.0);
			rgbIn.deliveredG = TdV2Plane(w, h, 500.0);
			rgbIn.deliveredB = TdV2Plane(w, h, 500.0);
			rgbIn.codedDeltaCb = codedDeltaCb;
			rgbIn.codedDeltaCr = codedDeltaCr;
			const ChromaGpuApplyResult rgbRes = guard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, rgbIn, &reg);
			Assert::IsTrue(rgbRes.succeeded && rgbRes.dispatchCount == 1,
				L"MED-1 ApplyChromaDeltaGpu RGB 4:4:4 path must allocate RGB chroma textures and dispatch on WARP");

			const uint64_t liveChromaBytes = guard.engine.AllocatedPersistentChromaVramBytes();
			const uint64_t estChromaBytes = TdV2GpuEngine::EstimatedChromaVramBytes(w, h);
			const uint64_t liveTotalBytes = guard.engine.AllocatedPersistentVramBytes();
			const uint64_t estRefWithChromaBytes =
				TdV2GpuEngine::EstimatedPersistentVramBytes(w, h, cellPx, Preset::Reference, /*includeChroma=*/true);

			Assert::AreEqual(estChromaBytes, liveChromaBytes,
				FormatMsg("Opus MED-1: live AllocatedPersistentChromaVramBytes (%.0f B) must equal EstimatedChromaVramBytes (%.0f B)",
					static_cast<double>(liveChromaBytes), static_cast<double>(estChromaBytes)).c_str());
			Assert::AreEqual(estRefWithChromaBytes, liveTotalBytes,
				FormatMsg("Opus MED-1: live AllocatedPersistentVramBytes (%.0f B) must equal EstimatedPersistentVramBytes(Reference, includeChroma=true) (%.0f B)",
					static_cast<double>(liveTotalBytes), static_cast<double>(estRefWithChromaBytes)).c_str());

			// Mandatory Same-Input Negative Control (Rule 3):
			// Once ApplyChromaDeltaGpu allocates all 6 persistent chroma textures, a luma-only estimate (includeChroma=false)
			// genuinely under-reports live AllocatedPersistentVramBytes(), whereas includeChroma=true covers it 100%!
			const uint64_t lumaOnlyEst =
				TdV2GpuEngine::EstimatedPersistentVramBytes(w, h, cellPx, Preset::Reference, /*includeChroma=*/false);
			Assert::IsTrue(lumaOnlyEst < liveTotalBytes,
				FormatMsg("Negative control: luma-only EstimatedPersistentVramBytes(includeChroma=false) (%.0f B) MUST strictly under-report live AllocatedPersistentVramBytes (%.0f B) after ApplyChromaDeltaGpu",
					static_cast<double>(lumaOnlyEst), static_cast<double>(liveTotalBytes)).c_str());

			// Release(gpu) MUST free all persistent textures back to exact 0!
			guard.engine.Release(ctx.gpu);
			Assert::AreEqual(static_cast<uint64_t>(0u), guard.engine.AllocatedPersistentLumaVramBytes(),
				L"Release(gpu) must reset AllocatedPersistentLumaVramBytes() to 0");
			Assert::AreEqual(static_cast<uint64_t>(0u), guard.engine.AllocatedPersistentChromaVramBytes(),
				L"Release(gpu) must reset AllocatedPersistentChromaVramBytes() to 0");
			Assert::AreEqual(static_cast<uint64_t>(0u), guard.engine.AllocatedPersistentVramBytes(),
				L"Release(gpu) must reset AllocatedPersistentVramBytes() to 0");

			// ---- Part B: Preset::RealTime Zero-Copy vs Internal-Output Live Allocation Proof ----
			{
				const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
				const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
				const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
				const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, kTdMapsTexFormat);
				Assert::IsNotNull(fmtR32);
				Assert::IsNotNull(fmtRG32);
				Assert::IsNotNull(fmtRGBA32);
				Assert::IsNotNull(fmtTdMaps);

				OwnedTex inRecTex(ctx.gpu), inCleanTex(ctx.gpu), inPrevTex(ctx.gpu), inNextTex(ctx.gpu);
				OwnedTex outYTex(ctx.gpu), outCleanTex(ctx.gpu), outDeltaTex(ctx.gpu);
				OwnedTex outMapsTex(ctx.gpu), outDiagTex(ctx.gpu), outGuardTex(ctx.gpu), outWarpDiagTex(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inRecTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inCleanTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inPrevTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inNextTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCleanTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDeltaTex.tex, w, h, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outMapsTex.tex, cw, 3 * ch, fmtTdMaps, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDiagTex.tex, cw, ch, fmtRGBA32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outGuardTex.tex, cw, ch, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outWarpDiagTex.tex, cw, ch, fmtRG32, true, true, false, true));

				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inRecTex.tex, curClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inCleanTex.tex, curClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inPrevTex.tex, prevClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inNextTex.tex, nextClean));

				GpuFrameInput rtIn;
				rtIn.seq = 1711;
				rtIn.w = w;
				rtIn.h = h;
				rtIn.receivedYTex = inRecTex.tex;
				rtIn.cleanYTex = inCleanTex.tex;
				rtIn.hasCleanSplit = true;
				rtIn.activeRect = full;
				rtIn.prevPeak = { inPrevTex.tex, &stillMf, false };
				rtIn.nextPeak = { inNextTex.tex, &stillMf, false };
				rtIn.retainedGrainVar = retainedGrainVar;
				rtIn.faceMask = &faceMask;
				rtIn.hasStepPrior = true;
				rtIn.estimatedStepDelta = 24.0;
				rtIn.deadZonePhi = kDeadZonePhiInter;
				rtIn.zeroCoeffFraction = 0.35;

				const Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
				const uint64_t estRtZc = TdV2GpuEngine::EstimatedPersistentVramBytes(
					w, h, cellPx, Preset::RealTime, /*includeChroma=*/false, /*includeRealTimeInternalOutputs=*/false);
				const uint64_t estRtInt = TdV2GpuEngine::EstimatedPersistentVramBytes(
					w, h, cellPx, Preset::RealTime, /*includeChroma=*/false, /*includeRealTimeInternalOutputs=*/true);

				// B1: RealTime zero-copy with caller-owned output textures
				GpuEngineGuard rtZcGuard(ctx.gpu, cfgRt);
				GpuFrameOutput rtZcOut;
				rtZcOut.outputYTex = outYTex.tex;
				rtZcOut.outputCleanTex = outCleanTex.tex;
				rtZcOut.tdDeltaTex = outDeltaTex.tex;
				rtZcOut.tdMapsTex = outMapsTex.tex;
				rtZcOut.diagFlagsTex = outDiagTex.tex;
				rtZcOut.guardCellTex = outGuardTex.tex;
				rtZcOut.warpDiagTex = outWarpDiagTex.tex;
				StandInRegistry siRtZc;
				Assert::IsTrue(rtZcGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, rtIn, rtZcOut, nullptr, &siRtZc),
					L"RealTime zero-copy ProcessFrameGpu must succeed");
				const uint64_t liveRtZc = rtZcGuard.engine.AllocatedPersistentLumaVramBytes();
				Assert::IsTrue(liveRtZc > 0u && liveRtZc <= estRtZc,
					FormatMsg("Opus MED-1: RealTime zero-copy live luma bytes (%.0f B) must be in (0, %.0f B]",
						static_cast<double>(liveRtZc), static_cast<double>(estRtZc)).c_str());

				// B2: RealTime with nullptr output textures (engine allocates internal fallback outputs!)
				GpuEngineGuard rtIntGuard(ctx.gpu, cfgRt);
				GpuFrameOutput rtIntOut; // All caller output textures intentionally nullptr
				StandInRegistry siRtInt;
				Assert::IsTrue(rtIntGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, rtIn, rtIntOut, nullptr, &siRtInt),
					L"RealTime internal-output ProcessFrameGpu must succeed");
				const uint64_t liveRtInt = rtIntGuard.engine.AllocatedPersistentLumaVramBytes();
				Assert::IsTrue(liveRtInt > estRtZc,
					FormatMsg("Negative control: RealTime internal-output live luma bytes (%.0f B) MUST exceed zero-copy estimate (%.0f B)",
						static_cast<double>(liveRtInt), static_cast<double>(estRtZc)).c_str());
				Assert::IsTrue(liveRtInt <= estRtInt,
					FormatMsg("Opus MED-1: RealTime internal-output live luma bytes (%.0f B) MUST be <= includeRealTimeInternalOutputs estimate (%.0f B)",
						static_cast<double>(liveRtInt), static_cast<double>(estRtInt)).c_str());

				rtZcGuard.engine.Release(ctx.gpu);
				rtIntGuard.engine.Release(ctx.gpu);
				Assert::AreEqual(static_cast<uint64_t>(0u), rtZcGuard.engine.AllocatedPersistentVramBytes());
				Assert::AreEqual(static_cast<uint64_t>(0u), rtIntGuard.engine.AllocatedPersistentVramBytes());
			}

			// ---- Part C: MakeVramUser(includeChroma=true) 3-Level Stepped Shedding & PlanVram Integration ----
			{
				const VpSkeleton::VramUser vUserChroma =
					TdV2GpuEngine::MakeVramUser(w, h, cellPx, Preset::Reference, /*includeChroma=*/true);
				Assert::AreEqual(static_cast<size_t>(3u), vUserChroma.levels.size(),
					L"MakeVramUser(includeChroma=true) must expose 3 stepped levels [luma+chroma, luma-only, 0]");
				Assert::AreEqual(estRefWithChromaBytes, vUserChroma.levels[0],
					L"MakeVramUser(includeChroma=true) level 0 must equal luma + chroma persistent bytes");
				Assert::AreEqual(estRefLumaBytes, vUserChroma.levels[1],
					L"MakeVramUser(includeChroma=true) level 1 must equal luma-only persistent bytes");
				Assert::AreEqual(static_cast<uint64_t>(0u), vUserChroma.levels[2],
					L"MakeVramUser(includeChroma=true) level 2 must be 0 (off)");

				const std::vector<VpSkeleton::ArenaRequest> reqs =
					TdV2GpuEngine::ArenaRequests(ctx.gpu, w, h, cellPx, Preset::Reference);
				const VpSkeleton::VramUser arenaExtra = VpSkeleton::ScratchArenaExtraUser(reqs);
				const uint64_t totalWithChroma =
					TdV2GpuEngine::EstimatedVramBytes(w, h, cellPx, Preset::Reference, /*includeChroma=*/true);
				const uint64_t totalLumaOnly =
					TdV2GpuEngine::EstimatedVramBytes(w, h, cellPx, Preset::Reference, /*includeChroma=*/false);

				VpSkeleton::GovernorInput govIn;
				govIn.headroom = VpSkeleton::kHeadroomStart;
				govIn.ownUsageBytes = 0;
				govIn.card.vramUsageBytes = 0;
				govIn.card.vramBudgetBytes =
					static_cast<uint64_t>(std::ceil(static_cast<double>(totalWithChroma) / VpSkeleton::kHeadroomStart)) + 4096u;
				govIn.users.push_back(vUserChroma);
				govIn.users.push_back(arenaExtra);

				const VpSkeleton::GovernorPlan fullPlan = VpSkeleton::PlanVram(govIn);
				Assert::IsTrue(fullPlan.fits, L"MakeVramUser(includeChroma=true) + ScratchArenaExtra must fit in exact working-set budget");
				Assert::AreEqual(0u, fullPlan.steps, L"Full luma+chroma budget must require 0 shed steps");
				Assert::AreEqual(totalWithChroma, fullPlan.totalBytes,
					L"Governor totalBytes must equal EstimatedVramBytes(Reference, includeChroma=true)");

				// Tighter budget fitting luma+scratch (not luma+chroma+scratch) steps cleanly to level 1 (luma only)!
				VpSkeleton::GovernorInput tightGov = govIn;
				tightGov.card.vramBudgetBytes =
					static_cast<uint64_t>(std::ceil(static_cast<double>(totalLumaOnly) / VpSkeleton::kHeadroomStart)) + 4096u;
				const VpSkeleton::GovernorPlan steppedPlan = VpSkeleton::PlanVram(tightGov);
				const VpSkeleton::UserGrant* tdGrant = steppedPlan.Find(VpSkeleton::kUserTemporalDetail);
				Assert::IsNotNull(tdGrant);
				Assert::IsTrue(steppedPlan.fits && tdGrant->reduced && !tdGrant->shed,
					L"Tighter budget fitting luma+scratch must shed GPU chroma (level 1) rather than shedding TD completely");
				Assert::AreEqual(estRefLumaBytes, tdGrant->bytes,
					L"Stepped TD grant must keep exact luma-only persistent bytes");
			}
			ctx.AssertCleanLog("OpusMed1ActualAllocatedPersistentTexturesCoveredByVramEstimate");
		}

		// =========================================================================
		// 15. Opus Repeat Audit LOW-5: Undersized faceMask Engages Visible Stand-In
		//     and Fails Closed Conservatively on Out-of-Range Trailing Cells (GPU)
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(OpusLow5UndersizedFaceMaskEngagesVisibleStandInAndFailsClosed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OpusLow5UndersizedFaceMaskEngagesVisibleStandInAndFailsClosed)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();
			const int w = 64;
			const int h = 64;
			const int cellPx = 16;
			const int cw = w / cellPx; // 4
			const int ch = h / cellPx; // 4 -> 16 cells
			const ActiveRect full = ActiveRect::Full(w, h);
			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			const TdV2Plane master = RenderScene(w, h, 0.0, 0.0);
			TdV2Plane curY(w, h, 0.0);
			for (size_t i = 0; i < master.v.size(); ++i)
				curY.v[i] = master.v[i] + 10.0; // Coherent +10.0 compression bias across all 16 cells
			const TdV2Plane prevClean = AddCodingDamage(master, 0.5, 17201u, 0.0, full);
			const TdV2Plane nextClean = AddCodingDamage(master, 0.5, 17202u, 0.0, full);

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.estimator = VarianceEstimator::A1_ThreeCorneredHat;
			cfg.pixelBoundKappa = 3.0;
			cfg.enableEmpiricalBayesShrinkage = false;
			FrameProcessInput baseIn;
			baseIn.seq = 1720;
			baseIn.receivedY = curY;
			baseIn.hasCleanSplit = true;
			baseIn.cleanY = curY;
			baseIn.activeRect = full;
			baseIn.prevPeak = { &prevClean, &stillMf, false };
			baseIn.nextPeak = { &nextClean, &stillMf, false };
			baseIn.hasStepPrior = true;
			baseIn.estimatedStepDelta = 24.0;
			baseIn.deadZonePhi = kDeadZonePhiInter;
			baseIn.zeroCoeffFraction = 0.35;

			// Mandatory Same-Input Negative Control (Rule 3): faceMask == nullptr MUST blend trailing cells 1..15!
			GpuEngineGuard unmaskedGuard(ctx.gpu, cfg);
			StandInRegistry regUnmasked;
			const GpuProcessResult resUnmasked =
				unmaskedGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, baseIn, nullptr, &regUnmasked);
			Assert::IsTrue(resUnmasked.succeeded, L"Negative control unmasked GPU ProcessFrame must succeed");
			Assert::IsFalse(regUnmasked.IsActive(StandInKind::FaceNonRigidMask),
				L"Negative control unmasked GPU run must not engage FaceNonRigidMask");
			Assert::IsFalse(regUnmasked.IsActive(StandInKind::FaceMaskSizeMismatch),
				L"Negative control unmasked GPU run must not engage FaceMaskSizeMismatch");
			Assert::AreEqual(static_cast<size_t>(0u), resUnmasked.faceMaskedCells);

			double maxTrailingUnmaskedDelta = 0.0;
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					if (x < cellPx && y < cellPx)
						continue; // Cell 0
					maxTrailingUnmaskedDelta = (std::max)(maxTrailingUnmaskedDelta, std::fabs(resUnmasked.tdDelta.at(x, y)));
				}
			}
			Assert::IsTrue(maxTrailingUnmaskedDelta > 0.5,
				FormatMsg("Negative control: GPU trailing cells 1..15 with faceMask==nullptr MUST receive real delta > 0.5 (got %.4f)",
					maxTrailingUnmaskedDelta).c_str());

			// Undersized non-empty faceMask (length 1 < 16, missing cells 1..15):
			// MUST visibly engage FaceNonRigidMask AND conservatively fail closed (delta == 0) on trailing cells 1..15!
			const std::vector<uint8_t> undersizedFaceMask{ 0u };
			FrameProcessInput undersizedIn = baseIn;
			undersizedIn.faceMask = &undersizedFaceMask;

			GpuEngineGuard undersizedGuard(ctx.gpu, cfg);
			StandInRegistry regUndersized;
			const GpuProcessResult resUndersized =
				undersizedGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, undersizedIn, nullptr, &regUndersized);

			Assert::IsTrue(regUndersized.IsActive(StandInKind::FaceNonRigidMask),
				L"Opus LOW-5: GPU undersized faceMask MUST visibly engage StandInKind::FaceNonRigidMask");
			Assert::IsTrue(regUndersized.IsActive(StandInKind::FaceMaskSizeMismatch),
				L"Opus LOW-5: GPU undersized faceMask MUST visibly engage StandInKind::FaceMaskSizeMismatch");
			Assert::AreEqual(w, resUndersized.outputY.w);
			Assert::AreEqual(h, resUndersized.outputY.h);

			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					if (x < cellPx && y < cellPx)
						continue; // Trailing cells 1..15 only
					if (!resUndersized.tdDelta.Empty())
					{
						Assert::IsTrue(std::fabs(resUndersized.tdDelta.at(x, y)) <= 1e-5,
							FormatMsg("Opus LOW-5: GPU undersized faceMask trailing cell pixel (%.0f,%.0f) tdDelta=%.6f MUST be 0.0",
								static_cast<double>(x), static_cast<double>(y), resUndersized.tdDelta.at(x, y)).c_str());
					}
					Assert::IsTrue(std::fabs(resUndersized.outputY.at(x, y) - curY.at(x, y)) <= 1e-4,
						FormatMsg("Opus LOW-5: GPU undersized faceMask trailing cell pixel (%.0f,%.0f) outputY=%.4f != received=%.4f",
							static_cast<double>(x), static_cast<double>(y), resUndersized.outputY.at(x, y), curY.at(x, y)).c_str());
				}
			}

			// Also verify ProcessFrameGpu rejects a dimension-mismatched GPU faceMaskTex (1x1 != 4x4) cleanly & visibly!
			{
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

				const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
				Assert::IsNotNull(fmtR32);

				OwnedTex inRecTex(ctx.gpu), outYTex(ctx.gpu), badFaceMaskTex(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, inRecTex.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outYTex.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, badFaceMaskTex.tex, 1, 1, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, inRecTex.tex, curY));

				GpuFrameInput badTexIn;
				badTexIn.seq = 1721;
				badTexIn.w = w;
				badTexIn.h = h;
				badTexIn.receivedYTex = inRecTex.tex;
				badTexIn.activeRect = full;
				badTexIn.faceMaskTex = badFaceMaskTex.tex; // 1x1 != cellsW x cellsH (4x4)!
				badTexIn.hasStepPrior = true;
				badTexIn.estimatedStepDelta = 24.0;

				GpuFrameOutput badTexOut;
				badTexOut.outputYTex = outYTex.tex;
				GpuEngineGuard badTexGuard(ctx.gpu, cfg);
				StandInRegistry siBadTex;
				const bool ok = badTexGuard.engine.ProcessFrameGpu(
					ctx.gpu, ctx.dispatch, badTexIn, badTexOut, nullptr, &siBadTex);
				Assert::IsFalse(ok, L"Opus LOW-5: ProcessFrameGpu MUST fail cleanly on dimension-mismatched faceMaskTex");
				Assert::IsFalse(badTexOut.succeeded, L"Opus LOW-5: mismatched faceMaskTex must leave out.succeeded == false");
				Assert::IsTrue(siBadTex.IsActive(StandInKind::FaceMaskSizeMismatch),
					L"Opus LOW-5: ProcessFrameGpu mismatched faceMaskTex MUST visibly engage StandInKind::FaceMaskSizeMismatch");
			}
			ctx.AssertCleanLog("OpusLow5UndersizedFaceMaskEngagesVisibleStandInAndFailsClosed");
		}

		// =========================================================================
		// 17. PROD-9.4 / #14b: C21 RGBA16F td.maps Contract, Format-Mismatch Fail-Closed,
		//     FXC-Safe 65504.0 Saturation Telemetry, and C20 Late-Carry Shed Ordering
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(C21TdMapsRgba16fContractSaturationAndC20LateCarryShedOrder)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(C21TdMapsRgba16fContractSaturationAndC20LateCarryShedOrder)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();
			const int w = 64, h = 64, cw = 4, ch = 4;
			const ActiveRect full = ActiveRect::Full(w, h);
			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			struct OwnedTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit OwnedTex(pl_gpu g) : gpu(g) {}
				~OwnedTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				OwnedTex(const OwnedTex&) = delete;
				OwnedTex& operator=(const OwnedTex&) = delete;
			};

			const pl_fmt fmtR32    = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			const pl_fmt fmtTdMaps = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, kTdMapsTexFormat);
			Assert::IsNotNull(fmtR32); Assert::IsNotNull(fmtRGBA32); Assert::IsNotNull(fmtTdMaps);

			// (1) Negative control: passing RGBA32F out.tdMapsTex MUST fail closed visibly!
			{
				OwnedTex tRec(ctx.gpu), tRef(ctx.gpu), tOutY(ctx.gpu), tBadMaps(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRec.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRef.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutY.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tBadMaps.tex, cw, 3 * ch, fmtRGBA32, true, true, false, true));
				const TdV2Plane base = RenderScene(w, h, 0.0, 0.0);
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRec.tex, base));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRef.tex, base));

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				GpuEngineGuard guard(ctx.gpu, cfg);
				GpuFrameInput gi{};
				gi.seq = 1801u; gi.w = w; gi.h = h;
				gi.receivedYTex = tRec.tex; gi.cleanYTex = tRec.tex; gi.hasCleanSplit = true;
				gi.activeRect = full;
				gi.prevPeak = { tRef.tex, &stillMf, false };
				gi.nextPeak = { tRef.tex, &stillMf, false };
				GpuFrameOutput go{};
				go.outputYTex = tOutY.tex;
				go.tdMapsTex = tBadMaps.tex; // Wrong format: RGBA32F != kTdMapsTexFormat (RGBA16F)!
				StandInRegistry si;
				const bool ok = guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, nullptr, &si);
				Assert::IsFalse(ok, L"C21: RGBA32F out.tdMapsTex must fail closed");
				Assert::IsFalse(go.succeeded, L"C21: RGBA32F out.tdMapsTex must set succeeded=false");
				Assert::IsTrue(si.IsActive(StandInKind::GpuDispatchFailed),
					L"C21: RGBA32F out.tdMapsTex mismatch must visibly engage GpuDispatchFailed");
			}

			// (2) High-variance (1e6 code^2) residual energy saturates cleanly to 65504.0f (finite, never +Inf/NaN)
			//     and reports tdMapsResidualSaturatedCells > 0 on BOTH readbackCellDiagnostics=true and false!
			{
				TdV2Plane highCur(w, h, 8192.0), highRef(w, h, 8192.0);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						// High-amplitude L/M/H reference vs flat valley -> L+M+H C[0][0] >> 3 * 65504.0 (FP16 max)!
						const double wave = 2000.0 * std::sin(2.0 * kPi * x / 32.0)
						                  + 1500.0 * std::sin(2.0 * kPi * x / 10.0)
						                  + 1000.0 * std::sin(2.0 * kPi * x / 4.0) * std::cos(2.0 * kPi * y / 4.0);
						highRef.at(x, y) = 8192.0 + wave;
						highCur.at(x, y) = 8192.0;
					}
				}
				OwnedTex tRec(ctx.gpu), tRef(ctx.gpu), tOutY(ctx.gpu), tGoodMaps(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRec.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRef.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutY.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tGoodMaps.tex, cw, 3 * ch, fmtTdMaps, true, true, false, true));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRec.tex, highCur));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRef.tex, highRef));

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.sourceBits = 16;
				cfg.enableCarryForward = false;
				cfg.enableLongAnchor = false;
				for (bool doReadback : { true, false })
				{
					GpuEngineGuard guard(ctx.gpu, cfg);
					GpuFrameInput gi{};
					gi.seq = doReadback ? 1811u : 1812u; gi.w = w; gi.h = h;
					gi.receivedYTex = tRec.tex; gi.cleanYTex = tRec.tex; gi.hasCleanSplit = true;
					gi.activeRect = full;
					gi.prevPeak = { tRef.tex, &stillMf, false };
					gi.nextPeak = { tRef.tex, &stillMf, false };
					gi.hasStepPrior = true; gi.estimatedStepDelta = 2000.0;
					GpuFrameOutput go{};
					go.outputYTex = tOutY.tex;
					go.tdMapsTex = tGoodMaps.tex;
					go.readbackCellDiagnostics = doReadback;
					Assert::IsTrue(guard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, nullptr, nullptr),
						L"C21: High-variance RGBA16F ProcessFrameGpu must succeed");
					Assert::IsTrue(go.tdMapsResidualSaturatedCells > 0u,
						L"C21: High-variance residual (>65504) must report tdMapsResidualSaturatedCells > 0");
					std::vector<float> mapsRaw(static_cast<size_t>(cw * 3 * ch * 4), 0.0f);
					Assert::IsTrue(Detail::DownloadTdMapsFloats(ctx.gpu, tGoodMaps.tex, mapsRaw.data()));
					for (float v : mapsRaw)
					{
						Assert::IsTrue(std::isfinite(v), L"C21: RGBA16F td.maps must never overflow to +Inf or NaN");
						Assert::IsTrue(std::fabs(v) <= kTdMapsHalfMax + 1e-3f,
							L"C21: RGBA16F td.maps values must stay clamped within +/-65504.0");
					}
				}
			}

			// (3) C20: Unified MakeVramUserForConfig sheds lateCarryBytes FIRST before chroma and luma!
			{
				const Config cfg4k = MakeRealTime4k60Preset(Mode::On);
				const uint64_t lateCarryBytes = TdV2GpuLateCarryController::EstimatedPersistentVramBytes(3840, 2160);
				Assert::IsTrue(lateCarryBytes > 0u, L"Late carry persistent VRAM estimate must be > 0");
				const VpSkeleton::VramUser uNoLc = TdV2GpuEngine::MakeVramUserForConfig(
					3840, 2160, DeliveredChromaFormat::Yuv420, ChromaSubsampling::Yuv420, cfg4k, false, false, 0u);
				const VpSkeleton::VramUser uWithLc = TdV2GpuEngine::MakeVramUserForConfig(
					3840, 2160, DeliveredChromaFormat::Yuv420, ChromaSubsampling::Yuv420, cfg4k, false, false, lateCarryBytes);
				Assert::AreEqual(static_cast<int>(VpSkeleton::kUserTemporalDetail), static_cast<int>(uWithLc.id));
				Assert::AreEqual(uNoLc.levels.size() + 1u, uWithLc.levels.size(),
					L"C20: Passing lateCarryBytes must add one shed level ahead of chroma+luma");
				Assert::AreEqual(uNoLc.levels[0] + lateCarryBytes, uWithLc.levels[0],
					L"C20: Top VRAM level must equal luma + chroma + lateCarryBytes");
				Assert::AreEqual(uNoLc.levels[0], uWithLc.levels[1],
					L"C20: First shed step must drop lateCarryBytes while keeping luma + chroma intact");
				for (size_t i = 1; i < uWithLc.levels.size(); ++i)
					Assert::IsTrue(uWithLc.levels[i] < uWithLc.levels[i - 1],
						L"C20: VRAM shed levels must be strictly decreasing");
				Assert::AreEqual(static_cast<uint64_t>(0u), uWithLc.levels.back(),
					L"C20: Final VRAM shed level must be 0");
			}
			ctx.AssertCleanLog("C21TdMapsRgba16fContractSaturationAndC20LateCarryShedOrder");
		}

		// =========================================================================
		// 18. PROD-9.5 / #10c: Multi-Frame DPB anchorHomography_ Chain, Flash Break,
		//     StandInKind::AnchorHomographyChainAbsent, and CPU-vs-GPU WARP Parity
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(DpbAnchorHomographyChainFlashInvalidationAndCpuGpuParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DpbAnchorHomographyChainFlashInvalidationAndCpuGpuParity)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();
			const int w = 64, h = 64, cw = 4, ch = 4;
			const ActiveRect full = ActiveRect::Full(w, h);
			const double stepDx = 0.75, stepDy = -0.5;
			Homography3x3 stepH{};
			stepH.valid = true;
			const double stepHVals[9] = { 1.0, 0.0, -stepDx, 0.0, 1.0, -stepDy, 0.0, 0.0, 1.0 };
			for (int i = 0; i < 9; ++i) stepH.h[i] = stepHVals[i];

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.enableLongAnchor = false;
			cfg.enableCarryForward = false;
			cfg.enableAnchoredCarry = true;
			cfg.enableDpbDetailBankV2 = true;
			cfg.enableDpbHomographyTracking = true;

			TdV2ReferenceEngine cpuEng(cfg);
			GpuEngineGuard gpuGuard(ctx.gpu, cfg);

			const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
			// Frame 0: confirmed peak seeds DPB bank and resets anchorHomography_ = Identity.
			const TdV2Plane f0Master = RenderScene(w, h, 0.0, 0.0);
			{
				FrameProcessInput in0{};
				in0.seq = 0; in0.receivedY = f0Master; in0.cleanY = f0Master; in0.hasCleanSplit = true;
				in0.activeRect = full; in0.isConfirmedPeak = true;
				const FrameProcessResult c0 = cpuEng.ProcessFrame(in0);
				const GpuProcessResult g0 = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in0, nullptr, nullptr);
				Assert::IsTrue(g0.succeeded);
				Assert::IsTrue(MaxAbsDiffFull(c0.outputY, g0.outputY) <= kGpuCpuParityTol);
			}

			// Frames 1..4: compose per-frame stepCameraHomography across 4 frames; verify dpbHomographyUsed & <= 1e-3 parity!
			for (int f = 1; f <= 4; ++f)
			{
				const TdV2Plane curM = RenderScene(w, h, f * stepDx, f * stepDy);
				const TdV2Plane curV = AddCodingDamage(curM, 12.0, static_cast<uint32_t>(1900 + f), 0.0, full);
				const TdV2Plane refM = RenderScene(w, h, (f - 1) * stepDx, (f - 1) * stepDy);
				const CellMotionField prevMv = CellMotionField::Uniform(cw, ch, -stepDx, -stepDy, -stepDx, -stepDy, RegionMotionClass::Camera);
				const CellMotionField ancMv  = CellMotionField::Uniform(cw, ch, -f * stepDx, -f * stepDy, -f * stepDx, -f * stepDy, RegionMotionClass::Camera);

				FrameProcessInput inF{};
				inF.seq = static_cast<uint64_t>(f);
				inF.receivedY = curV; inF.cleanY = curV; inF.hasCleanSplit = true;
				inF.activeRect = full;
				inF.hasStepPrior = true; inF.estimatedStepDelta = 24.0;
				inF.prevPeak = { &refM, &prevMv, false };
				inF.hasAnchorComposedMotion = true;
				inF.anchorComposedMotion = ancMv;
				inF.stepCameraHomography = stepH;

				StandInRegistry cSi, gSi;
				const FrameProcessResult cRes = cpuEng.ProcessFrame(inF, &cSi);
				const GpuProcessResult gRes = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inF, nullptr, &gSi);
				Assert::IsTrue(gRes.succeeded, L"DPB H-chain GPU ProcessFrame failed");
				if (f >= 2)
				{
					Assert::IsTrue(cRes.dpbHomographyUsed && gRes.dpbHomographyUsed,
						L"PROD-9.5: DPB multi-frame anchorHomography_ must be active on frames >= 2 (anchorAgeFrames >= 2)");
				}
				Assert::IsFalse(cSi.IsActive(StandInKind::AnchorHomographyChainAbsent) ||
				                gSi.IsActive(StandInKind::AnchorHomographyChainAbsent),
					L"Healthy step H-chain must not report AnchorHomographyChainAbsent");
				Assert::IsTrue(MaxAbsDiffFull(cRes.outputY, gRes.outputY) <= kGpuCpuParityTol,
					FormatMsg("PROD-9.5: DPB H-chain frame %.0f CPU vs GPU diff=%.6f > 1e-3",
						static_cast<double>(f), MaxAbsDiffFull(cRes.outputY, gRes.outputY)).c_str());
			}

			// Frame 5: Flash frame breaks anchorHomography_ identically on CPU & GPU!
			{
				const TdV2Plane flashY(w, h, 900.0);
				FrameProcessInput inFlash{};
				inFlash.seq = 5; inFlash.receivedY = flashY; inFlash.cleanY = flashY; inFlash.hasCleanSplit = true;
				inFlash.activeRect = full; inFlash.isFlash = true;
				const FrameProcessResult cF = cpuEng.ProcessFrame(inFlash);
				const GpuProcessResult gF = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inFlash, nullptr, nullptr);
				Assert::IsTrue(cF.flashAbstained && gF.succeeded && gF.flashAbstained);
			}

			// Frame 6 (post-flash): anchorHomography_ was broken by flash -> MUST NOT reuse stale pre-flash H,
			// and MUST visibly report AnchorHomographyChainAbsent on BOTH CPU and GPU while matching <= 1e-3!
			{
				const TdV2Plane curM6 = RenderScene(w, h, 6.0 * stepDx, 6.0 * stepDy);
				const TdV2Plane curV6 = AddCodingDamage(curM6, 12.0, 1906u, 0.0, full);
				const TdV2Plane refM5 = RenderScene(w, h, 5.0 * stepDx, 5.0 * stepDy);
				const CellMotionField prevMv = CellMotionField::Uniform(cw, ch, -stepDx, -stepDy, -stepDx, -stepDy, RegionMotionClass::Camera);
				const CellMotionField ancMv6 = CellMotionField::Uniform(cw, ch, -6.0 * stepDx, -6.0 * stepDy, -6.0 * stepDx, -6.0 * stepDy, RegionMotionClass::Camera);

				FrameProcessInput in6{};
				in6.seq = 6; in6.receivedY = curV6; in6.cleanY = curV6; in6.hasCleanSplit = true;
				in6.activeRect = full; in6.hasStepPrior = true; in6.estimatedStepDelta = 24.0;
				in6.prevPeak = { &refM5, &prevMv, false };
				in6.hasAnchorComposedMotion = true;
				in6.anchorComposedMotion = ancMv6;
				in6.stepCameraHomography = stepH; // Even with valid stepH, broken chain stays invalid until next re-anchor!

				StandInRegistry cSi6, gSi6;
				const FrameProcessResult c6 = cpuEng.ProcessFrame(in6, &cSi6);
				const GpuProcessResult g6 = gpuGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in6, nullptr, &gSi6);
				Assert::IsTrue(g6.succeeded);
				Assert::IsFalse(c6.dpbHomographyUsed || g6.dpbHomographyUsed,
					L"PROD-9.5: Flash-broken anchorHomography_ chain MUST NOT reuse stale pre-flash homography");
				Assert::IsTrue(cSi6.IsActive(StandInKind::AnchorHomographyChainAbsent) &&
				               gSi6.IsActive(StandInKind::AnchorHomographyChainAbsent),
					L"PROD-9.5: Broken anchorHomography_ chain must visibly report AnchorHomographyChainAbsent on CPU & GPU");
				Assert::IsTrue(MaxAbsDiffFull(c6.outputY, g6.outputY) <= kGpuCpuParityTol,
					L"PROD-9.5: Post-flash CPU vs GPU parity > 1e-3");
			}
			ctx.AssertCleanLog("DpbAnchorHomographyChainFlashInvalidationAndCpuGpuParity");
		}

		// =========================================================================
		// 19. Idle VRAM Reclaim Contract (`FeatureTextureIdle::Releaser`) Across
		//     TdV2GpuEngine, TdV2ChromaGpuEngine, and TdV2GpuLateCarryController
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(TdV2IdleReclaimContractAcrossLumaChromaAndLateCarry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdV2IdleReclaimContractAcrossLumaChromaAndLateCarry)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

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

			struct ChromaEngineGuard
			{
				pl_gpu gpu = nullptr;
				TdV2ChromaGpuEngine engine;
				explicit ChromaEngineGuard(pl_gpu g, const Config& cfg = Config{})
					: gpu(g), engine(cfg) {}
				~ChromaEngineGuard() { engine.Release(gpu); }
				ChromaEngineGuard(const ChromaEngineGuard&) = delete;
				ChromaEngineGuard& operator=(const ChromaEngineGuard&) = delete;
			};

			struct LateCarryGuard
			{
				pl_gpu gpu = nullptr;
				TdV2GpuLateCarryController ctrl;
				explicit LateCarryGuard(pl_gpu g) : gpu(g) {}
				~LateCarryGuard() { ctrl.Reset(gpu); }
				LateCarryGuard(const LateCarryGuard&) = delete;
				LateCarryGuard& operator=(const LateCarryGuard&) = delete;
			};

			const int w = 64;
			const int h = 64;
			const int cellPx = 16;
			const int cw = w / cellPx;
			const int ch = h / cellPx;
			const int cW = w / 2;
			const int cH = h / 2;
			const ActiveRect full = ActiveRect::Full(w, h);
			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			Config lumaCfg = MakePreset(Preset::Reference, Mode::On);
			lumaCfg.enableLongAnchor = false;
			lumaCfg.enableCarryForward = true;
			lumaCfg.enableA2eEmpiricalPrior = false;

			Config chromaCfg = MakePreset(Preset::Reference, Mode::On);
			chromaCfg.enableLongAnchor = false;
			chromaCfg.enableAnchoredCarry = true;
			chromaCfg.enableDpbDetailBankV2 = true;
			chromaCfg.enableA2eEmpiricalPrior = false;

			GpuEngineGuard lumaGuard(ctx.gpu, lumaCfg);
			ChromaEngineGuard chromaGuard(ctx.gpu, chromaCfg);
			LateCarryGuard lcGuard(ctx.gpu);

			// Verify default idle settings before customization.
			const FeatureTextureIdle::Settings defIdle{};
			Assert::AreEqual(defIdle.idleSeconds, lumaGuard.engine.IdleTimeoutSeconds(), 1e-9, L"Default luma IdleTimeoutSeconds mismatch");
			Assert::AreEqual(defIdle.idleSeconds, chromaGuard.engine.IdleTimeoutSeconds(), 1e-9, L"Default chroma IdleTimeoutSeconds mismatch");
			Assert::AreEqual(defIdle.idleSeconds, lcGuard.ctrl.IdleTimeoutSeconds(), 1e-9, L"Default late-carry IdleTimeoutSeconds mismatch");
			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(0u), chromaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(0u), lcGuard.ctrl.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.IdleThrashBackoffs());
			Assert::AreEqual(static_cast<uint64_t>(0u), chromaGuard.engine.IdleThrashBackoffs());
			Assert::AreEqual(static_cast<uint64_t>(0u), lcGuard.ctrl.IdleThrashBackoffs());

			// Custom hysteresis settings: idle = 4 s, maxIdle = 16 s, thrashWindow = 10 s.
			FeatureTextureIdle::Settings idleSettings{};
			idleSettings.idleSeconds = 4.0;
			idleSettings.maxIdleSeconds = 16.0;
			idleSettings.thrashWindowSeconds = 10.0;
			lumaGuard.engine.SetIdleSettings(idleSettings);
			chromaGuard.engine.SetIdleSettings(idleSettings);
			lcGuard.ctrl.SetIdleSettings(idleSettings);
			Assert::AreEqual(4.0, lumaGuard.engine.IdleTimeoutSeconds(), 1e-9);
			Assert::AreEqual(4.0, chromaGuard.engine.IdleTimeoutSeconds(), 1e-9);
			Assert::AreEqual(4.0, lcGuard.ctrl.IdleTimeoutSeconds(), 1e-9);

			// Prepare deterministic inputs for all 3 engines.
			ComplexSceneBundle f0 = BuildComplexFrame(0, 1.5, 0.5, /*stampSpecialRegions=*/true);
			ComplexSceneBundle f1 = BuildComplexFrame(1, 1.5, 0.5, /*stampSpecialRegions=*/true);

			ChromaGpuApplyInput lumaChApplyIn{};
			lumaChApplyIn.lumaW = w;
			lumaChApplyIn.lumaH = h;
			lumaChApplyIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
			lumaChApplyIn.codedSubsampling = ChromaSubsampling::Yuv420;
			lumaChApplyIn.siting = SitingSpec::Left();
			lumaChApplyIn.activeRect = f1.active;
			lumaChApplyIn.deliveredCb = TdV2Plane(cW, cH, 500.0);
			lumaChApplyIn.deliveredCr = TdV2Plane(cW, cH, 520.0);
			lumaChApplyIn.codedDeltaCb = TdV2Plane(cW, cH, 2.5);
			lumaChApplyIn.codedDeltaCr = TdV2Plane(cW, cH, -1.75);

			auto runLumaSequence = [&](uint64_t baseSeq, ChromaGpuApplyResult& outChApply) -> GpuProcessResult
			{
				FrameProcessInput in0 = MakeFrameInput(f0, baseSeq, /*withPeaks=*/false, /*transformIdentified8x8=*/false, /*isCut=*/true);
				const GpuProcessResult r0 = lumaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in0, nullptr, nullptr);
				Assert::IsTrue(r0.succeeded && lumaGuard.engine.HasCarry(), L"Luma seed frame failed");

				FrameProcessInput in1 = MakeFrameInput(f1, baseSeq + 1u, /*withPeaks=*/true, /*transformIdentified8x8=*/false, /*isCut=*/false);
				const GpuProcessResult r1 = lumaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in1, nullptr, nullptr);
				Assert::IsTrue(r1.succeeded && r1.carryUsed, L"Luma active frame failed");

				outChApply = lumaGuard.engine.ApplyChromaDeltaGpu(ctx.gpu, ctx.dispatch, lumaChApplyIn, nullptr);
				Assert::IsTrue(outChApply.succeeded && outChApply.dispatchCount > 0, L"ApplyChromaDeltaGpu failed");
				return r1;
			};

			TdV2Plane chMasterCb(cW, cH, 0.0), chMasterCr(cW, cH, 0.0);
			TdV2Plane chCurCb(cW, cH, 0.0), chCurCr(cW, cH, 0.0);
			for (int cy = 0; cy < cH; ++cy)
			{
				for (int cx = 0; cx < cW; ++cx)
				{
					const double baseCb = 512.0 + 40.0 * std::sin(2.0 * kPi * cx / 13.0) * std::cos(2.0 * kPi * cy / 11.0);
					const double baseCr = 512.0 - 36.0 * std::cos(2.0 * kPi * cx / 15.0) * std::sin(2.0 * kPi * cy / 9.0);
					chMasterCb.at(cx, cy) = baseCb;
					chMasterCr.at(cx, cy) = baseCr;
					chCurCb.at(cx, cy) = baseCb + 6.0 * std::cos(2.0 * kPi * (cx + cy) / 7.0);
					chCurCr.at(cx, cy) = baseCr - 5.5 * std::sin(2.0 * kPi * (cx - cy) / 7.0);
				}
			}

			auto runChromaSequence = [&](uint64_t baseSeq) -> ChromaGpuProcessResult
			{
				chromaGuard.engine.Reset();
				ChromaProcessInput cIn0{};
				cIn0.seq = baseSeq;
				cIn0.deliveredFormat = DeliveredChromaFormat::Yuv420;
				cIn0.codedSubsampling = ChromaSubsampling::Yuv420;
				cIn0.siting = SitingSpec::Left();
				cIn0.lumaW = w;
				cIn0.lumaH = h;
				cIn0.activeRect = full;
				cIn0.receivedCb = chMasterCb;
				cIn0.receivedCr = chMasterCr;
				cIn0.cleanCb = chMasterCb;
				cIn0.cleanCr = chMasterCr;
				cIn0.hasCleanSplit = true;
				cIn0.isCutOrSpanInvalid = false;
				cIn0.isAnchorFrame = true;
				cIn0.hasStepPrior = true;
				cIn0.estimatedStepDelta = 24.0;
				const ChromaGpuProcessResult c0 = chromaGuard.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, cIn0, nullptr, nullptr);
				Assert::IsTrue(c0.succeeded && chromaGuard.engine.HasChromaAnchor(), L"Chroma anchor seed frame failed");

				ChromaProcessInput cIn1{};
				cIn1.seq = baseSeq + 1u;
				cIn1.deliveredFormat = DeliveredChromaFormat::Yuv420;
				cIn1.codedSubsampling = ChromaSubsampling::Yuv420;
				cIn1.siting = SitingSpec::Left();
				cIn1.lumaW = w;
				cIn1.lumaH = h;
				cIn1.activeRect = full;
				cIn1.receivedCb = chCurCb;
				cIn1.receivedCr = chCurCr;
				cIn1.cleanCb = chCurCb;
				cIn1.cleanCr = chCurCr;
				cIn1.hasCleanSplit = true;
				cIn1.prevPeak = { &chMasterCb, &chMasterCr, &stillMf, false };
				cIn1.nextPeak = { &chMasterCb, &chMasterCr, &stillMf, false };
				cIn1.hasStepPrior = true;
				cIn1.estimatedStepDelta = 24.0;
				const ChromaGpuProcessResult c1 = chromaGuard.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, cIn1, nullptr, nullptr);
				Assert::IsTrue(c1.succeeded && c1.dispatchCount > 0, L"Chroma active K=2 frame failed");
				return c1;
			};

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			Assert::IsNotNull(fmtR32, L"R32F format unsupported on WARP");
			OwnedTex lcOnTimeDeltaTex(ctx.gpu), lcOnTimeCleanTex(ctx.gpu), lcLateCleanTex(ctx.gpu), lcOutDeltaTex(ctx.gpu);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, lcOnTimeDeltaTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, lcOnTimeCleanTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, lcLateCleanTex.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, lcOutDeltaTex.tex, w, h, fmtR32, true, true, false, true));

			const TdV2Plane lcMaster = RenderScene(w, h, 0.0, 0.0);
			TdV2Plane lcInitDelta(w, h, 4.5);
			TdV2Plane lcLateCur(w, h, 0.0);
			for (size_t i = 0; i < lcLateCur.v.size(); ++i)
				lcLateCur.v[i] = lcMaster.v[i] - 9.0; // wClean - curC = +9.0 > 0, matching +4.5 delta direction
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, lcOnTimeDeltaTex.tex, lcInitDelta));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, lcOnTimeCleanTex.tex, lcMaster));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, lcLateCleanTex.tex, lcLateCur));

			auto runLateCarrySequence = [&](TdV2GpuLateCarryController& ctrl, uint64_t baseSeq) -> TdV2Plane
			{
				Assert::IsTrue(ctrl.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, baseSeq, lcOnTimeDeltaTex.tex, lcOnTimeCleanTex.tex),
					L"LateCarry OnOnTimeFrameGpu failed");
				GpuLateCarryInput lcIn{};
				lcIn.seq = baseSeq + 1u;
				lcIn.curCleanTex = lcLateCleanTex.tex;
				lcIn.active = full;
				lcIn.cpuMotion = &stillMf;
				lcIn.stepTotalVar = 64.0;
				lcIn.pixelBoundKappa = 2.0;
				lcIn.cellPx = cellPx;
				const GpuLateCarryDecision dec = ctrl.OnLateFrameGpu(ctx.gpu, ctx.dispatch, lcIn, lcOutDeltaTex.tex);
				Assert::IsTrue(dec.carried && !dec.expired, L"LateCarry OnLateFrameGpu failed to carry");
				TdV2Plane outDelta;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, lcOutDeltaTex.tex, w, h, outDelta));
				return outDelta;
			};

			// ---- Step 1: Real frame runs allocate persistent GPU textures (> 0 bytes) on ALL 3 engines ----
			ChromaGpuApplyResult lumaChApply0{};
			const GpuProcessResult lumaOut0 = runLumaSequence(10u, lumaChApply0);
			const ChromaGpuProcessResult chromaOut0 = runChromaSequence(10u);
			const TdV2Plane lcOut0 = runLateCarrySequence(lcGuard.ctrl, 10u);

			const uint64_t lumaVram0 = lumaGuard.engine.AllocatedPersistentVramBytes();
			const uint64_t chromaVram0 = chromaGuard.engine.AllocatedPersistentVramBytes();
			const uint64_t lcVram0 = lcGuard.ctrl.AllocatedPersistentVramBytes();
			Assert::IsTrue(lumaGuard.engine.AllocatedPersistentLumaVramBytes() > 0u &&
			               lumaGuard.engine.AllocatedPersistentChromaVramBytes() > 0u &&
			               lumaVram0 > 0u,
				L"TdV2GpuEngine must hold > 0 persistent luma & chroma-apply VRAM bytes after real frame run");
			Assert::IsTrue(chromaVram0 > 0u && chromaGuard.engine.HasChromaAnchor(),
				L"TdV2ChromaGpuEngine must hold > 0 persistent VRAM bytes after real frame run");
			Assert::AreEqual(TdV2GpuLateCarryController::EstimatedPersistentVramBytes(w, h, cellPx), lcVram0,
				L"TdV2GpuLateCarryController live persistent VRAM must match EstimatedPersistentVramBytes 1:1");
			Assert::IsTrue(lcVram0 > 0u && lcGuard.ctrl.HasStoredDelta(),
				L"TdV2GpuLateCarryController must hold > 0 persistent VRAM bytes after real frame run");

			// Non-vacuity: all 3 outputs carry genuine non-zero finite temporal repair!
			Assert::IsTrue(MaxAbsDiffRect(lumaOut0.outputY, f1.receivedY, f1.active) > 2.0, L"Luma baseline repair vacuous");
			Assert::IsTrue(MaxAbsDiffFull(chromaOut0.outputCb, chCurCb) > 1.0 &&
			               MaxAbsDiffFull(chromaOut0.outputCr, chCurCr) > 1.0, L"Chroma baseline repair vacuous");
			AssertAllFinitePlane(lcOut0, L"LateCarry baseline output non-finite");
			Assert::IsTrue(MaxAbsPlane(lcOut0, full) > 2.0, L"LateCarry baseline delta vacuous");

			// ---- Step 2: Active negative control (repeated active TickIdle keeps VRAM allocated & releases == 0) ----
			for (double tActive : { 0.0, 3.0, 6.0, 12.0, 25.0 })
			{
				Assert::IsFalse(lumaGuard.engine.TickIdle(ctx.gpu, true, tActive), L"Active Luma TickIdle must return false");
				Assert::IsFalse(chromaGuard.engine.TickIdle(ctx.gpu, true, tActive), L"Active Chroma TickIdle must return false");
				Assert::IsFalse(lcGuard.ctrl.TickIdle(ctx.gpu, true, tActive), L"Active LateCarry TickIdle must return false");
			}
			Assert::AreEqual(lumaVram0, lumaGuard.engine.AllocatedPersistentVramBytes(), L"Active Luma TickIdle must preserve VRAM");
			Assert::AreEqual(chromaVram0, chromaGuard.engine.AllocatedPersistentVramBytes(), L"Active Chroma TickIdle must preserve VRAM");
			Assert::AreEqual(lcVram0, lcGuard.ctrl.AllocatedPersistentVramBytes(), L"Active LateCarry TickIdle must preserve VRAM");
			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(0u), chromaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(0u), lcGuard.ctrl.IdleReleaseCount());

			// Pre-expiry inactive tick (elapsed = 3.9 s < idleSeconds = 4.0 s) must NOT release!
			Assert::IsFalse(lumaGuard.engine.TickIdle(ctx.gpu, false, 28.9), L"Pre-expiry Luma TickIdle must not release");
			Assert::IsFalse(chromaGuard.engine.TickIdle(ctx.gpu, false, 28.9), L"Pre-expiry Chroma TickIdle must not release");
			Assert::IsFalse(lcGuard.ctrl.TickIdle(ctx.gpu, false, 28.9), L"Pre-expiry LateCarry TickIdle must not release");
			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(0u), chromaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(0u), lcGuard.ctrl.IdleReleaseCount());

			// ---- Step 3: gpu == nullptr guard past idleSeconds (zero crash, zero false IdleReleaseCount increment!) ----
			Assert::IsFalse(lumaGuard.engine.TickIdle(nullptr, false, 30.0),
				L"Luma TickIdle(nullptr, false) past idleSeconds must return false");
			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.IdleReleaseCount(),
				L"Luma TickIdle(nullptr, false) must NOT falsely increment IdleReleaseCount()");
			Assert::AreEqual(lumaVram0, lumaGuard.engine.AllocatedPersistentVramBytes(),
				L"Luma TickIdle(nullptr, false) must not null-leak persistent textures");

			Assert::IsFalse(chromaGuard.engine.TickIdle(nullptr, false, 30.0),
				L"Chroma TickIdle(nullptr, false) past idleSeconds must return false");
			Assert::AreEqual(static_cast<uint64_t>(0u), chromaGuard.engine.IdleReleaseCount(),
				L"Chroma TickIdle(nullptr, false) must NOT falsely increment IdleReleaseCount()");
			Assert::AreEqual(chromaVram0, chromaGuard.engine.AllocatedPersistentVramBytes(),
				L"Chroma TickIdle(nullptr, false) must not null-leak persistent textures");

			{
				// Unallocated LateCarry (ownerGpu_ == nullptr) + allocated LateCarry nullptr guards:
				LateCarryGuard lcNoGpu(ctx.gpu);
				lcNoGpu.ctrl.SetIdleSettings(idleSettings);
				Assert::IsFalse(lcNoGpu.ctrl.TickIdle(nullptr, true, 0.0));
				Assert::IsFalse(lcNoGpu.ctrl.TickIdle(nullptr, false, 30.0),
					L"LateCarry TickIdle(nullptr, false) without ownerGpu_ must return false");
				Assert::AreEqual(static_cast<uint64_t>(0u), lcNoGpu.ctrl.IdleReleaseCount(),
					L"LateCarry TickIdle(nullptr, false) without ownerGpu_ must NOT increment IdleReleaseCount()");

				LateCarryGuard lcAllocNull(ctx.gpu);
				lcAllocNull.ctrl.SetIdleSettings(idleSettings);
				(void)runLateCarrySequence(lcAllocNull.ctrl, 50u);
				Assert::IsTrue(lcAllocNull.ctrl.AllocatedPersistentVramBytes() > 0u);
				Assert::IsFalse(lcAllocNull.ctrl.TickIdle(ctx.gpu, true, 0.0));
				const bool lcNullRel = lcAllocNull.ctrl.TickIdle(nullptr, false, 30.0);
				Assert::IsTrue(lcNullRel, L"LateCarry TickIdle(nullptr, false) with valid ownerGpu_ must release via ownerGpu_");
				Assert::AreEqual(static_cast<uint64_t>(1u), lcAllocNull.ctrl.IdleReleaseCount());
				Assert::AreEqual(static_cast<uint64_t>(0u), lcAllocNull.ctrl.AllocatedPersistentVramBytes());
				Assert::IsFalse(lcAllocNull.ctrl.HasStoredDelta());
			}

			// ---- Step 4: Idle expiry release (elapsed = 5.0 s >= 4.0 s) & clean identical reactivation ----
			Assert::IsTrue(lumaGuard.engine.HasReleasableGpuResources());
			Assert::IsTrue(chromaGuard.engine.HasReleasableGpuResources());
			Assert::IsTrue(lumaGuard.engine.TickIdle(ctx.gpu, false, 30.0), L"Luma idle expiry must release textures");
			Assert::IsTrue(chromaGuard.engine.TickIdle(ctx.gpu, false, 30.0), L"Chroma idle expiry must release textures");
			Assert::IsTrue(lcGuard.ctrl.TickIdle(ctx.gpu, false, 30.0), L"LateCarry idle expiry must release textures");

			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.AllocatedPersistentLumaVramBytes());
			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.AllocatedPersistentChromaVramBytes());
			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.AllocatedPersistentVramBytes());
			Assert::IsFalse(lumaGuard.engine.HasReleasableGpuResources(), L"Luma private scratch + SSBO must also release on TickIdle");
			Assert::IsFalse(lumaGuard.engine.HasCarry(), L"Luma carry state must be cleared on idle release");

			Assert::AreEqual(static_cast<uint64_t>(0u), chromaGuard.engine.AllocatedPersistentVramBytes());
			Assert::IsFalse(chromaGuard.engine.HasReleasableGpuResources(), L"Chroma private scratch + SSBO must also release on TickIdle");
			Assert::IsFalse(chromaGuard.engine.HasChromaAnchor(), L"Chroma anchor must be cleared on idle release");

			Assert::AreEqual(static_cast<uint64_t>(0u), lcGuard.ctrl.AllocatedPersistentVramBytes());
			Assert::IsFalse(lcGuard.ctrl.HasStoredDelta(), L"LateCarry stored delta must be cleared on idle release");

			Assert::AreEqual(static_cast<uint64_t>(1u), lumaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(1u), chromaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(1u), lcGuard.ctrl.IdleReleaseCount());

			// Repeated inactive tick while already released must NOT double-increment IdleReleaseCount().
			Assert::IsFalse(lumaGuard.engine.TickIdle(ctx.gpu, false, 33.0));
			Assert::IsFalse(chromaGuard.engine.TickIdle(ctx.gpu, false, 33.0));
			Assert::IsFalse(lcGuard.ctrl.TickIdle(ctx.gpu, false, 33.0));
			Assert::AreEqual(static_cast<uint64_t>(1u), lumaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(1u), chromaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(1u), lcGuard.ctrl.IdleReleaseCount());

			// Re-run all 3 engines after idle release: zero stale-handle crash & bit-identical outputs!
			ChromaGpuApplyResult lumaChApply1{};
			const GpuProcessResult lumaOut1 = runLumaSequence(200u, lumaChApply1);
			const ChromaGpuProcessResult chromaOut1 = runChromaSequence(200u);
			const TdV2Plane lcOut1 = runLateCarrySequence(lcGuard.ctrl, 200u);

			Assert::AreEqual(lumaVram0, lumaGuard.engine.AllocatedPersistentVramBytes(), L"Luma VRAM must reallocate cleanly");
			Assert::AreEqual(chromaVram0, chromaGuard.engine.AllocatedPersistentVramBytes(), L"Chroma VRAM must reallocate cleanly");
			Assert::AreEqual(lcVram0, lcGuard.ctrl.AllocatedPersistentVramBytes(), L"LateCarry VRAM must reallocate cleanly");

			Assert::AreEqual(0.0, MaxAbsDiffFull(lumaOut1.outputY, lumaOut0.outputY),
				L"Luma outputY after idle release must match pre-release run bit-for-bit");
			Assert::AreEqual(0.0, MaxAbsDiffFull(lumaOut1.outputClean, lumaOut0.outputClean),
				L"Luma outputClean after idle release must match pre-release run bit-for-bit");
			Assert::AreEqual(0.0, MaxAbsDiffFull(lumaChApply1.outCb, lumaChApply0.outCb),
				L"ApplyChromaDeltaGpu outCb after idle release must match pre-release run bit-for-bit");
			Assert::AreEqual(0.0, MaxAbsDiffFull(chromaOut1.outputCb, chromaOut0.outputCb),
				L"Chroma outputCb after idle release must match pre-release run bit-for-bit");
			Assert::AreEqual(0.0, MaxAbsDiffFull(chromaOut1.outputCr, chromaOut0.outputCr),
				L"Chroma outputCr after idle release must match pre-release run bit-for-bit");
			Assert::AreEqual(0.0, MaxAbsDiffFull(lcOut1, lcOut0),
				L"LateCarry delta after idle release must match pre-release run bit-for-bit");

			// ---- Step 5: Thrash backoff (reactivation at t = 36.0 within thrashWindowSeconds = 10.0) ----
			Assert::IsFalse(lumaGuard.engine.TickIdle(ctx.gpu, true, 36.0));
			Assert::IsFalse(chromaGuard.engine.TickIdle(ctx.gpu, true, 36.0));
			Assert::IsFalse(lcGuard.ctrl.TickIdle(ctx.gpu, true, 36.0));

			Assert::AreEqual(static_cast<uint64_t>(1u), lumaGuard.engine.IdleThrashBackoffs());
			Assert::AreEqual(static_cast<uint64_t>(1u), chromaGuard.engine.IdleThrashBackoffs());
			Assert::AreEqual(static_cast<uint64_t>(1u), lcGuard.ctrl.IdleThrashBackoffs());
			Assert::AreEqual(8.0, lumaGuard.engine.IdleTimeoutSeconds(), 1e-9, L"Luma thrash backoff must double timeout 4 -> 8 s");
			Assert::AreEqual(8.0, chromaGuard.engine.IdleTimeoutSeconds(), 1e-9, L"Chroma thrash backoff must double timeout 4 -> 8 s");
			Assert::AreEqual(8.0, lcGuard.ctrl.IdleTimeoutSeconds(), 1e-9, L"LateCarry thrash backoff must double timeout 4 -> 8 s");

			// At t = 41.0 (elapsed = 5.0 s: >= min idle 4.0 s, but < backed-off 8.0 s), normal memoryPressure=false MUST NOT release!
			Assert::IsFalse(lumaGuard.engine.TickIdle(ctx.gpu, false, 41.0, /*memoryPressure=*/false));
			Assert::IsFalse(chromaGuard.engine.TickIdle(ctx.gpu, false, 41.0, /*memoryPressure=*/false));
			Assert::IsFalse(lcGuard.ctrl.TickIdle(ctx.gpu, false, 41.0, /*memoryPressure=*/false));
			Assert::IsTrue(lumaGuard.engine.AllocatedPersistentVramBytes() > 0u);
			Assert::IsTrue(chromaGuard.engine.AllocatedPersistentVramBytes() > 0u);
			Assert::IsTrue(lcGuard.ctrl.AllocatedPersistentVramBytes() > 0u);
			Assert::AreEqual(static_cast<uint64_t>(1u), lumaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(1u), chromaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(1u), lcGuard.ctrl.IdleReleaseCount());

			// ---- Step 6: memoryPressure = true uses minimum idleSeconds (4.0 s) floor immediately at t = 41.0! ----
			Assert::IsTrue(lumaGuard.engine.TickIdle(ctx.gpu, false, 41.0, /*memoryPressure=*/true),
				L"Luma memoryPressure=true must release using minimum idleSeconds floor (5.0 >= 4.0)");
			Assert::IsTrue(chromaGuard.engine.TickIdle(ctx.gpu, false, 41.0, /*memoryPressure=*/true),
				L"Chroma memoryPressure=true must release using minimum idleSeconds floor (5.0 >= 4.0)");
			Assert::IsTrue(lcGuard.ctrl.TickIdle(ctx.gpu, false, 41.0, /*memoryPressure=*/true),
				L"LateCarry memoryPressure=true must release using minimum idleSeconds floor (5.0 >= 4.0)");

			Assert::AreEqual(static_cast<uint64_t>(0u), lumaGuard.engine.AllocatedPersistentVramBytes());
			Assert::AreEqual(static_cast<uint64_t>(0u), chromaGuard.engine.AllocatedPersistentVramBytes());
			Assert::AreEqual(static_cast<uint64_t>(0u), lcGuard.ctrl.AllocatedPersistentVramBytes());
			Assert::AreEqual(static_cast<uint64_t>(2u), lumaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(2u), chromaGuard.engine.IdleReleaseCount());
			Assert::AreEqual(static_cast<uint64_t>(2u), lcGuard.ctrl.IdleReleaseCount());

			// Reactivation outside thrashWindowSeconds (t = 55.0, 55.0 - 41.0 = 14.0 >= 10.0) must NOT increment thrash backoff,
			// while two more thrash cycles cap cleanly at maxIdleSeconds (16.0 s).
			(void)runLumaSequence(300u, lumaChApply1);
			(void)runChromaSequence(300u);
			(void)runLateCarrySequence(lcGuard.ctrl, 300u);
			Assert::IsFalse(lumaGuard.engine.TickIdle(ctx.gpu, true, 55.0));
			Assert::IsFalse(chromaGuard.engine.TickIdle(ctx.gpu, true, 55.0));
			Assert::IsFalse(lcGuard.ctrl.TickIdle(ctx.gpu, true, 55.0));
			Assert::AreEqual(static_cast<uint64_t>(1u), lumaGuard.engine.IdleThrashBackoffs());
			Assert::AreEqual(static_cast<uint64_t>(1u), chromaGuard.engine.IdleThrashBackoffs());
			Assert::AreEqual(static_cast<uint64_t>(1u), lcGuard.ctrl.IdleThrashBackoffs());
			Assert::AreEqual(8.0, lumaGuard.engine.IdleTimeoutSeconds(), 1e-9);

			// Release at t = 64.0 (>= 8 s), thrash at t = 66.0 (-> 16 s), pressure-release at t = 71.0, thrash at t = 73.0 (capped at 16 s).
			Assert::IsTrue(lumaGuard.engine.TickIdle(ctx.gpu, false, 64.0));
			Assert::IsTrue(chromaGuard.engine.TickIdle(ctx.gpu, false, 64.0));
			Assert::IsTrue(lcGuard.ctrl.TickIdle(ctx.gpu, false, 64.0));
			(void)runLumaSequence(400u, lumaChApply1);
			(void)runChromaSequence(400u);
			(void)runLateCarrySequence(lcGuard.ctrl, 400u);
			Assert::IsFalse(lumaGuard.engine.TickIdle(ctx.gpu, true, 66.0));
			Assert::IsFalse(chromaGuard.engine.TickIdle(ctx.gpu, true, 66.0));
			Assert::IsFalse(lcGuard.ctrl.TickIdle(ctx.gpu, true, 66.0));
			Assert::AreEqual(16.0, lumaGuard.engine.IdleTimeoutSeconds(), 1e-9);
			Assert::AreEqual(16.0, chromaGuard.engine.IdleTimeoutSeconds(), 1e-9);
			Assert::AreEqual(16.0, lcGuard.ctrl.IdleTimeoutSeconds(), 1e-9);

			Assert::IsTrue(lumaGuard.engine.TickIdle(ctx.gpu, false, 71.0, /*memoryPressure=*/true));
			Assert::IsTrue(chromaGuard.engine.TickIdle(ctx.gpu, false, 71.0, /*memoryPressure=*/true));
			Assert::IsTrue(lcGuard.ctrl.TickIdle(ctx.gpu, false, 71.0, /*memoryPressure=*/true));
			(void)runLumaSequence(500u, lumaChApply1);
			(void)runChromaSequence(500u);
			(void)runLateCarrySequence(lcGuard.ctrl, 500u);
			Assert::IsFalse(lumaGuard.engine.TickIdle(ctx.gpu, true, 73.0));
			Assert::IsFalse(chromaGuard.engine.TickIdle(ctx.gpu, true, 73.0));
			Assert::IsFalse(lcGuard.ctrl.TickIdle(ctx.gpu, true, 73.0));
			Assert::AreEqual(16.0, lumaGuard.engine.IdleTimeoutSeconds(), 1e-9, L"IdleTimeoutSeconds must cap at maxIdleSeconds (16.0)");
			Assert::AreEqual(16.0, chromaGuard.engine.IdleTimeoutSeconds(), 1e-9, L"IdleTimeoutSeconds must cap at maxIdleSeconds (16.0)");
			Assert::AreEqual(16.0, lcGuard.ctrl.IdleTimeoutSeconds(), 1e-9, L"IdleTimeoutSeconds must cap at maxIdleSeconds (16.0)");
			Assert::AreEqual(static_cast<uint64_t>(3u), lumaGuard.engine.IdleThrashBackoffs());
			Assert::AreEqual(static_cast<uint64_t>(3u), chromaGuard.engine.IdleThrashBackoffs());
			Assert::AreEqual(static_cast<uint64_t>(3u), lcGuard.ctrl.IdleThrashBackoffs());

			// ---- Step 7 (MEDIUM-2): Null-arena private-scratch-only run with AllocatedPersistentVramBytes() == 0u ----
			// Verifies TickIdle still detects & reclaims private `priv*` scratch textures and `paramSsbo_` via
			// HasReleasableGpuResources() even when zero persistent staging/anchor/EB/summary textures are allocated!
			{
				const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
				const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
				Assert::IsNotNull(fmtRG32);
				Assert::IsNotNull(fmtRGBA32);

				OwnedTex zpRecUv(ctx.gpu), zpPrevUv(ctx.gpu), zpOutCD(ctx.gpu), zpOutDUv(ctx.gpu), zpOutDD(ctx.gpu);
				OwnedTex zpMotVec(ctx.gpu), zpMotMeta(ctx.gpu), zpPrior(ctx.gpu);
				OwnedTex zpLumaW(ctx.gpu), zpLumaDiag(ctx.gpu), zpLumaMg(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpRecUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpPrevUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpOutCD.tex, cW, cH, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpOutDUv.tex, cW, cH, fmtRGBA32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpOutDD.tex, cW, cH, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpMotVec.tex, 3 * cw, ch, fmtRGBA32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpMotMeta.tex, 3 * cw, ch, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpPrior.tex, cw, ch, fmtRGBA32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpLumaW.tex, 3 * cw, ch, fmtRGBA32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpLumaDiag.tex, 3 * cw, ch, fmtRGBA32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, zpLumaMg.tex, 3 * cw, ch, fmtRGBA32, true, false, true, false));

				std::vector<float> uvRecBuf(static_cast<size_t>(cW * cH * 2), 512.0f);
				std::vector<float> uvPrevBuf(static_cast<size_t>(cW * cH * 2), 516.0f);
				std::vector<float> mvZeroBuf(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
				std::vector<float> mmValidBuf(static_cast<size_t>(3 * cw * ch * 2), 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(3 * cw * ch); ++i)
					mmValidBuf[i * 2u + 1u] = 1.0f;
				std::vector<float> priorBuf(static_cast<size_t>(cw * ch * 4), 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(cw * ch); ++i)
					priorBuf[i * 4u + 2u] = 1.0f;
				std::vector<float> lumaWBuf(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
				std::vector<float> lumaDiagBuf(static_cast<size_t>(3 * cw * ch * 4), 36.0f);
				std::vector<float> lumaMgBuf(static_cast<size_t>(3 * cw * ch * 4), 1.0f);
				for (size_t i = 0; i < static_cast<size_t>(3 * cw * ch); ++i)
					lumaWBuf[i * 4u + 0u] = 0.5f;

				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, zpRecUv.tex, uvRecBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, zpPrevUv.tex, uvPrevBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, zpMotVec.tex, mvZeroBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, zpMotMeta.tex, mmValidBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, zpPrior.tex, priorBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, zpLumaW.tex, lumaWBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, zpLumaDiag.tex, lumaDiagBuf.data()));
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, zpLumaMg.tex, lumaMgBuf.data()));

				Config zpCfg = MakePreset(Preset::Reference, Mode::On);
				zpCfg.chromaReuseLumaWeights = true;
				zpCfg.enableLeanChromaLumaReuse = true;
				zpCfg.enableGpuCounterSummary = false;
				zpCfg.enableAnchoredCarry = false;
				zpCfg.enableDpbDetailBankV2 = false;

				ChromaEngineGuard zpGuard(ctx.gpu, zpCfg);
				zpGuard.engine.SetIdleSettings(idleSettings);

				RefRole zpRoles[kMaxBlendRefs] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::PrevPeak2, RefRole::Carry };

				ChromaGpuInput zpIn{};
				zpIn.seq = 600u;
				zpIn.lumaW = w;
				zpIn.lumaH = h;
				zpIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
				zpIn.codedSubsampling = ChromaSubsampling::Yuv420;
				zpIn.siting = SitingSpec::Left();
				zpIn.activeRect = full;
				zpIn.receivedTex = zpRecUv.tex;
				zpIn.cleanUvTex = zpRecUv.tex;
				zpIn.hasCleanSplit = true;
				zpIn.prevPeak = { zpPrevUv.tex, &stillMf, false };
				zpIn.motionVecTex = zpMotVec.tex;
				zpIn.motionMetaTex = zpMotMeta.tex;
				zpIn.cellPriorTex = zpPrior.tex;
				zpIn.hasStepPrior = true;
				zpIn.estimatedStepDelta = 24.0;
				zpIn.lumaCellWeightsTex = zpLumaW.tex;
				zpIn.lumaCellDiagCTex = zpLumaDiag.tex;
				zpIn.lumaMotionGateTex = zpLumaMg.tex;
				zpIn.lumaRefRoles = zpRoles;
				zpIn.lumaActiveRefCount = 1;

				ChromaGpuOutput zpOut{};
				zpOut.outCodedDeltaTex = zpOutCD.tex;
				zpOut.outDeliveredUvTex = zpOutDUv.tex;
				zpOut.outDeliveredDeltaTex = zpOutDD.tex;
				zpOut.readbackCellDiagnostics = false;

				Assert::IsTrue(zpGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, zpIn, zpOut, /*arena=*/nullptr, nullptr),
					L"MEDIUM-2 zero-persistent private-scratch Chroma run failed");
				Assert::IsTrue(zpOut.usedLeanLumaReuse, L"MEDIUM-2 setup: lean luma reuse must be active to skip C2 persistent allocs");
				Assert::AreEqual(static_cast<uint64_t>(0u), zpGuard.engine.AllocatedPersistentVramBytes(),
					L"MEDIUM-2 setup: prepacked zero-copy lean run must allocate 0 persistent VRAM bytes");
				Assert::IsTrue(zpGuard.engine.HasReleasableGpuResources(),
					L"MEDIUM-2: null-arena private scratch textures + paramSsbo_ must mark HasReleasableGpuResources() == true");
				Assert::IsFalse(zpGuard.engine.TickIdle(ctx.gpu, true, 0.0));
				Assert::IsTrue(zpGuard.engine.TickIdle(ctx.gpu, false, 10.0),
					L"MEDIUM-2: TickIdle must reclaim private scratch textures even when AllocatedPersistentVramBytes() == 0");
				Assert::AreEqual(static_cast<uint64_t>(1u), zpGuard.engine.IdleReleaseCount());
				Assert::IsFalse(zpGuard.engine.HasReleasableGpuResources(),
					L"MEDIUM-2: HasReleasableGpuResources() must be false after TickIdle release");
			}
			ctx.AssertCleanLog("TdV2IdleReclaimContractAcrossLumaChromaAndLateCarry");
		}

		// =========================================================================
		// 20. Compile-Time Specialized Shader Permutations (TD_REF_K = 1..3, Macro
		//     Guards, Stale Cache Keys, TD_CELL_PX = 16/32, Chroma Asymmetric Cb/Cr
		//     Luma-Reuse OFF/ON/Lean) & Adversarial Dirty-Tile NaN Guard (+ !flagsClear)
		// =========================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(TdV2SpecializedShaderPermutationsAndDirtyTileNanParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdV2SpecializedShaderPermutationsAndDirtyTileNanParity)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();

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

			struct ChromaEngineGuard
			{
				pl_gpu gpu = nullptr;
				TdV2ChromaGpuEngine engine;
				explicit ChromaEngineGuard(pl_gpu g, const Config& cfg = Config{})
					: gpu(g), engine(cfg) {}
				~ChromaEngineGuard() { engine.Release(gpu); }
				ChromaEngineGuard(const ChromaEngineGuard&) = delete;
				ChromaEngineGuard& operator=(const ChromaEngineGuard&) = delete;
			};

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtR32);
			Assert::IsNotNull(fmtRG32);
			Assert::IsNotNull(fmtRGBA32);

			auto uploadPackedUvRG32F = [&](pl_tex tex, const TdV2Plane& cb, const TdV2Plane& cr) -> bool
			{
				if (!tex || cb.w != cr.w || cb.h != cr.h || cb.Empty())
					return false;
				std::vector<float> buf(static_cast<size_t>(cb.w) * static_cast<size_t>(cb.h) * 2u, 0.0f);
				for (size_t i = 0; i < cb.v.size(); ++i)
				{
					buf[i * 2u + 0u] = static_cast<float>(cb.v[i]);
					buf[i * 2u + 1u] = static_cast<float>(cr.v[i]);
				}
				return Detail::UploadFloats(ctx.gpu, tex, buf.data());
			};

			auto downloadPackedUvRG32F = [&](pl_tex tex, int pw, int ph, TdV2Plane& outCb, TdV2Plane& outCr) -> bool
			{
				std::vector<float> buf(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 2u, 0.0f);
				if (!Detail::DownloadFloats(ctx.gpu, tex, buf.data()))
					return false;
				outCb = TdV2Plane(pw, ph, 0.0);
				outCr = TdV2Plane(pw, ph, 0.0);
				for (size_t i = 0; i < outCb.v.size(); ++i)
				{
					outCb.v[i] = static_cast<double>(buf[i * 2u + 0u]);
					outCr.v[i] = static_cast<double>(buf[i * 2u + 1u]);
				}
				return true;
			};

			auto downloadDeliveredUvRGBA32F = [&](pl_tex tex, int pw, int ph, TdV2Plane& outCb, TdV2Plane& outCr) -> bool
			{
				std::vector<float> buf(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4u, 0.0f);
				if (!Detail::DownloadFloats(ctx.gpu, tex, buf.data()))
					return false;
				outCb = TdV2Plane(pw, ph, 0.0);
				outCr = TdV2Plane(pw, ph, 0.0);
				for (size_t i = 0; i < outCb.v.size(); ++i)
				{
					outCb.v[i] = static_cast<double>(buf[i * 4u + 0u]);
					outCr.v[i] = static_cast<double>(buf[i * 4u + 1u]);
				}
				return true;
			};

			// =====================================================================
			// Part A: Luma Specialized Shader Permutations on ONE Shared Engine
			//   - TD_REF_K = 1, 2, 3
			//   - enableRegionTailoring, enableEdgeAwareWeightUpsample,
			//     enableNeighborhoodSoftClamp, enableSmoothLayer4Guard
			//   - Preset::Reference <-> Preset::RealTime (p1_cur_fine_down / p1_half_2d)
			//   - TD_CELL_PX = 16 -> 32 -> 16 (#if TD_CELL_PX > 16 subTiles > 1 loop!)
			// =====================================================================
			{
				const double camDx = 1.5;
				const double camDy = 0.5;
				ComplexSceneBundle f0 = BuildComplexFrame(0, camDx, camDy, /*stampSpecialRegions=*/true);
				ComplexSceneBundle f1 = BuildComplexFrame(1, camDx, camDy, /*stampSpecialRegions=*/true);

				// Plant localized fine impulses inside Camera cell (3, 2) on refs so 3x3 neighborhood 3-sigma
				// soft clamp (`#if TD_NEED_NBR_CLAMP`) genuinely engages when toggled ON!
				f1.prevClean.at(55, 39) += 22.0;
				f1.nextClean.at(57, 41) -= 22.0;

				// Explicit per-pixel edge silhouette map across x = 32 so edge-aware & region-tailoring branches engage.
				TdV2Plane edgeMap(f1.w, f1.h, 0.05);
				for (int y = 0; y < f1.h; ++y)
					for (int x = 30; x <= 34; ++x)
						edgeMap.at(x, y) = 0.95;

				// Reuse ONE TdV2GpuEngine across ALL permutations to expose any stale shader-cache key collision!
				GpuEngineGuard sharedLumaGuard(ctx.gpu, MakePreset(Preset::Reference, Mode::On));

				struct LumaPerm
				{
					const char* tag;
					int refK;
					Preset preset;
					bool regionTailoring;
					bool edgeUpsample;
					bool nbrSoftClamp;
					bool smoothL4Guard;
				};

				const LumaPerm perms[] = {
					{ "Luma-K1-Base",        1, Preset::Reference, false, false, false, true  },
					{ "Luma-K2-Base",        2, Preset::Reference, false, false, false, true  },
					{ "Luma-K3-Base",        3, Preset::Reference, false, false, false, true  },
					{ "Luma-K2-RegTailor",   2, Preset::Reference, true,  false, false, true  },
					{ "Luma-K2-EdgeUp",      2, Preset::Reference, false, true,  false, true  },
					{ "Luma-K2-NbrClamp",    2, Preset::Reference, false, false, true,  true  },
					{ "Luma-K2-NoSmoothL4",  2, Preset::Reference, false, false, false, false },
					{ "Luma-K3-AllMacros",   3, Preset::Reference, true,  true,  true,  false },
					{ "Luma-K1-AllMacros",   1, Preset::Reference, true,  true,  true,  true  },
					{ "Luma-K2-RealTime",    2, Preset::RealTime,  false, false, true,  true  },
					{ "Luma-K2-BackToRef",   2, Preset::Reference, false, false, false, true  },
				};

				TdV2Plane k2BaseOutY, k2RegOutY, k2EdgeOutY, k2ClampOutY, k2NoSmoothOutY, k2BackRefOutY;

				uint64_t seqCounter = 1000u;
				for (const LumaPerm& pm : perms)
				{
					Config cfg = MakePreset(pm.preset, Mode::On);
					cfg.enableLongAnchor = false;
					cfg.enableCarryForward = (pm.refK == 3);
					cfg.enableA2eEmpiricalPrior = false;
					cfg.enableRegionTailoring = pm.regionTailoring;
					cfg.enableEdgeAwareWeightUpsample = pm.edgeUpsample;
					cfg.enableNeighborhoodSoftClamp = pm.nbrSoftClamp;
					cfg.enableSmoothLayer4Guard = pm.smoothL4Guard;

					TdV2ReferenceEngine cpuEng(cfg);
					sharedLumaGuard.engine.SetConfig(cfg);
					sharedLumaGuard.engine.ResetCarry(ctx.gpu);

					if (pm.refK == 3)
					{
						FrameProcessInput seedIn = MakeFrameInput(f0, seqCounter++, /*withPeaks=*/false, /*transformIdentified8x8=*/false, /*isCut=*/true);
						const FrameProcessResult cSeed = cpuEng.ProcessFrame(seedIn, nullptr);
						const GpuProcessResult gSeed = sharedLumaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, seedIn, nullptr, nullptr);
						Assert::IsTrue(gSeed.succeeded && cpuEng.HasCarry() && sharedLumaGuard.engine.HasCarry());
						Assert::AreEqual(0.0, MaxAbsDiffFull(cSeed.outputY, gSeed.outputY));
					}

					FrameProcessInput in = MakeFrameInput(f1, seqCounter++, /*withPeaks=*/true, /*transformIdentified8x8=*/false, /*isCut=*/false);
					in.edgeMapPlane = &edgeMap;
					if (pm.refK == 1)
					{
						in.nextPeak = ReferenceInput{};
						in.hasCarryMotion = false;
					}
					else if (pm.refK == 2)
					{
						in.hasCarryMotion = false;
					}

					const FrameProcessResult cpuRes = cpuEng.ProcessFrame(in, nullptr);
					const GpuProcessResult gpuRes = sharedLumaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
					Assert::AreEqual(static_cast<size_t>(pm.refK), gpuRes.activeRefCount,
						FormatTagMsg(pm.tag, "activeRefCount mismatch").c_str());
					AssertCpuGpuFrameParity(cpuRes, gpuRes, f1.curClean, f1.receivedY, f1.active, pm.tag);
					Assert::AreEqual(cpuRes.guardViolationCells, gpuRes.guardViolationCells,
						FormatTagMsg(pm.tag, "guardViolationCells parity mismatch").c_str());
					if (!pm.regionTailoring)
					{
						Assert::IsTrue(gpuRes.guardViolationCells >= 1u,
							FormatTagMsg(pm.tag, "Layer-4 TdGuardPort must actively engage on non-tailored permutation").c_str());
					}

					if (std::strcmp(pm.tag, "Luma-K2-Base") == 0) k2BaseOutY = gpuRes.outputY;
					if (std::strcmp(pm.tag, "Luma-K2-RegTailor") == 0) k2RegOutY = gpuRes.outputY;
					if (std::strcmp(pm.tag, "Luma-K2-EdgeUp") == 0) k2EdgeOutY = gpuRes.outputY;
					if (std::strcmp(pm.tag, "Luma-K2-NbrClamp") == 0) k2ClampOutY = gpuRes.outputY;
					if (std::strcmp(pm.tag, "Luma-K2-NoSmoothL4") == 0) k2NoSmoothOutY = gpuRes.outputY;
					if (std::strcmp(pm.tag, "Luma-K2-BackToRef") == 0) k2BackRefOutY = gpuRes.outputY;
				}

				// Non-vacuity & cache-return proof: every macro toggle genuinely alters K=2 output (> 1e-4 codes),
				// and returning to Luma-K2-Base reproduces exact 0.0 diff!
				Assert::IsTrue(MaxAbsDiffFull(k2RegOutY, k2BaseOutY) > 1e-4, L"enableRegionTailoring macro branch vacuous");
				Assert::IsTrue(MaxAbsDiffFull(k2EdgeOutY, k2BaseOutY) > 1e-4, L"enableEdgeAwareWeightUpsample macro branch vacuous");
				Assert::IsTrue(MaxAbsDiffFull(k2ClampOutY, k2BaseOutY) > 1e-4, L"enableNeighborhoodSoftClamp macro branch vacuous");
				Assert::IsTrue(MaxAbsDiffFull(k2NoSmoothOutY, k2BaseOutY) > 1e-4, L"enableSmoothLayer4Guard toggle vacuous");
				Assert::AreEqual(0.0, MaxAbsDiffFull(k2BackRefOutY, k2BaseOutY),
					L"Switching presets/macros on shared TdV2GpuEngine must return bit-identically to K=2 Reference baseline");

				// TD_CELL_PX = 16 -> 32 -> 16 transition on the SAME shared TdV2GpuEngine (verifying `#if TD_CELL_PX > 16`
				// `subTiles > 1` loop in `p4_fused_apply_guard` with active Layer-4 grain guard violation!).
				{
					const int w32 = 64, h32 = 64, cpx32 = 32, cw32 = 2, ch32 = 2;
					const ActiveRect act32{ 0, 4, w32, h32 - 4 };
					TdV2Plane cur32 = f1.curClean;
					TdV2Plane rec32 = f1.receivedY;
					TdV2Plane prev32 = f1.prevClean;
					TdV2Plane next32 = f1.nextClean;
					// Stamp the entire top two 32x32 cells (y in [act32.y0, 32)) as smooth sky + leaked grain + own grain
					// (without mixing Overlay / DynamicTexture stripes from y in [16, 32)) so Layer-4 genuinely fires!
					std::mt19937 g32Rng(7832u);
					std::normal_distribution<double> g32Own(0.0, 1.5);
					std::normal_distribution<double> g32Leak(0.0, 6.0);
					std::normal_distribution<double> g32Code(0.0, 5.0);
					for (int y = act32.y0; y < 32; ++y)
					{
						for (int x = 0; x < w32; ++x)
						{
							const double sky = 420.0 + 0.35 * static_cast<double>(x) + 0.25 * static_cast<double>(y);
							prev32.at(x, y) = sky;
							next32.at(x, y) = sky;
							cur32.at(x, y) = sky + g32Leak(g32Rng) + g32Code(g32Rng);
							rec32.at(x, y) = cur32.at(x, y) + g32Own(g32Rng);
						}
					}
					FillLetterboxBars(cur32, act32, 64.0, 72.0);
					FillLetterboxBars(rec32, act32, 64.0, 72.0);
					FillLetterboxBars(prev32, act32, 130.0, 145.0);
					FillLetterboxBars(next32, act32, 135.0, 150.0);

					const CellMotionField prevMf32 = CellMotionField::Uniform(cw32, ch32, -camDx, -camDy, -camDx, -camDy, RegionMotionClass::Camera);
					const CellMotionField nextMf32 = CellMotionField::Uniform(cw32, ch32, +camDx, +camDy, +camDx, +camDy, RegionMotionClass::Camera);
					const std::vector<double> grainVar32 = { 36.0, 36.0, 0.0, 0.0 };

					for (bool smoothL4 : { true, false })
					{
						Config cfg32 = MakePreset(Preset::Reference, Mode::On);
						cfg32.cellPx = cpx32;
						cfg32.grainCellPx = cpx32;
						cfg32.enableLongAnchor = false;
						cfg32.enableCarryForward = false;
						cfg32.enableA2eEmpiricalPrior = false;
						cfg32.enableSmoothLayer4Guard = smoothL4;

						FrameProcessInput in32{};
						in32.seq = seqCounter++;
						in32.receivedY = rec32;
						in32.cleanY = cur32;
						in32.hasCleanSplit = true;
						in32.retainedGrainVar = grainVar32;
						in32.activeRect = act32;
						in32.prevPeak = { &prev32, &prevMf32, false };
						in32.nextPeak = { &next32, &nextMf32, false };
						in32.hasStepPrior = true;
						in32.estimatedStepDelta = 24.0;
						in32.deadZonePhi = kDeadZonePhiInter;
						in32.zeroCoeffFraction = 0.35;

						TdV2ReferenceEngine cpu32(cfg32);
						sharedLumaGuard.engine.SetConfig(cfg32);
						sharedLumaGuard.engine.ResetCarry(ctx.gpu);
						const FrameProcessResult cRes32 = cpu32.ProcessFrame(in32, nullptr);
						const GpuProcessResult gRes32 = sharedLumaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in32, nullptr, nullptr);
						Assert::AreEqual(cw32, gRes32.cellsW);
						Assert::AreEqual(ch32, gRes32.cellsH);
						Assert::IsTrue(cRes32.guardViolationCells >= 1u && gRes32.guardViolationCells >= 1u,
							L"TD_CELL_PX=32 must actively trigger Layer-4 guard on both CPU and GPU");
						AssertCpuGpuFrameParity(cRes32, gRes32, cur32, rec32, act32,
							smoothL4 ? "Luma-CellPx32-SmoothL4" : "Luma-CellPx32-DirectL4");
					}

					// Transition back 32 -> 16 on the SAME sharedLumaGuard and verify exact match to k2BaseOutY!
					Config cfgBack16 = MakePreset(Preset::Reference, Mode::On);
					cfgBack16.enableLongAnchor = false;
					cfgBack16.enableCarryForward = false;
					cfgBack16.enableA2eEmpiricalPrior = false;
					sharedLumaGuard.engine.SetConfig(cfgBack16);
					sharedLumaGuard.engine.ResetCarry(ctx.gpu);
					FrameProcessInput inBack16 = MakeFrameInput(f1, seqCounter++, /*withPeaks=*/true, /*transformIdentified8x8=*/false, /*isCut=*/false);
					inBack16.edgeMapPlane = &edgeMap;
					inBack16.hasCarryMotion = false;
					const GpuProcessResult gBack16 = sharedLumaGuard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, inBack16, nullptr, nullptr);
					Assert::IsTrue(gBack16.succeeded);
					Assert::AreEqual(0.0, MaxAbsDiffFull(gBack16.outputY, k2BaseOutY),
						L"TD_CELL_PX 32 -> 16 cache transition must match 16-px baseline bit-for-bit");
				}
			}

			// =====================================================================
			// Part B: Chroma reuseLumaWeights OFF vs ON (Non-Lean & Lean) Across
			//         K = 1, 2, 3 (`c3Hdr[0..11]`), `!canCacheSingle` Multi-Subtile
			//         `TD_CH_STORE_FINE_DIFF == 0` Guard, & Cb/Cr Swap Negative Control
			// =====================================================================
			{
				const int lumaW = 96;
				const int lumaH = 96;
				const int cellPx = 16;
				const int cw = lumaW / cellPx; // 6
				const int ch = lumaH / cellPx; // 6
				const int cW = lumaW / 2;      // 48
				const int cH = lumaH / 2;      // 48
				const ActiveRect fullLuma = ActiveRect::Full(lumaW, lumaH);
				// TopLeftType2 maps 4:2:0 coded (cx, cy) -> exact integer luma (2*cx, 2*cy), so 0-motion DPB
				// anchor canvas sampling on CPU matches GPU coded-grid chromaAnchorUvTex_ 1:1 at K = 3. This holds (P6 tests
				// writer, TdV2P6OracleTests.cpp test 1). The K=3 CPU/GPU difference the skip sites below used to excuse was the
				// CPU-only CHR-HIGH-4 anchor held-out veto (TdV2Chroma.cpp), added to the GPU by P-TD2 D1; K=3 parity is now
				// asserted at the OD-26 derived bound.
				const SitingSpec siting = SitingSpec::TopLeftType2();
				const double panX = 1.0;
				const double panY = -0.5;
				const CellMotionField prevMf = CellMotionField::Uniform(cw, ch, -panX, -panY, -panX, -panY, RegionMotionClass::Camera);
				const CellMotionField nextMf = CellMotionField::Uniform(cw, ch, +panX, +panY, +panX, +panY, RegionMotionClass::Camera);
				const CellMotionField zeroMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);

				auto sampleAsymCbAtLuma = [](double lx, double ly) -> double
				{
					return 512.0 + 48.0 * std::sin(2.0 * kPi * lx / 38.0 + 0.2)
					             + 16.0 * std::cos(2.0 * kPi * lx / 11.0)
					             + 8.0 * std::sin(2.0 * kPi * (lx / 5.4 + ly / 18.0));
				};
				auto sampleAsymCrAtLuma = [](double lx, double ly) -> double
				{
					return 512.0 - 44.0 * std::cos(2.0 * kPi * ly / 34.0 - 0.3)
					             + 15.0 * std::sin(2.0 * kPi * ly / 10.2)
					             - 9.0 * std::cos(2.0 * kPi * (ly / 5.2 - lx / 17.0));
				};

				auto addSmallRefDither = [](const TdV2Plane& base, uint32_t seed) -> TdV2Plane
				{
					TdV2Plane out = base;
					std::mt19937 rng(seed);
					std::uniform_real_distribution<double> ud(-0.6, 0.6);
					for (double& v : out.v)
						v += ud(rng);
					return out;
				};

				const TdV2Plane masterY  = RenderScene(lumaW, lumaH, 1.0 * panX, 1.0 * panY);
				const TdV2Plane prevRefY = addSmallRefDither(RenderScene(lumaW, lumaH, 0.0, 0.0), 20111u);
				const TdV2Plane nextRefY = addSmallRefDither(RenderScene(lumaW, lumaH, 2.0 * panX, 2.0 * panY), 20112u);
				const TdV2Plane ancRefY  = addSmallRefDither(masterY, 20113u);
				const TdV2Plane curY = AddCodingDamage(masterY, 9.0, 20101u, 0.30, fullLuma);

				TdV2Plane masterCb(cW, cH, 0.0), masterCr(cW, cH, 0.0);
				TdV2Plane prevCbBase(cW, cH, 0.0), prevCrBase(cW, cH, 0.0);
				TdV2Plane nextCbBase(cW, cH, 0.0), nextCrBase(cW, cH, 0.0);
				TdV2Plane curCb(cW, cH, 0.0), curCr(cW, cH, 0.0);
				for (int cy = 0; cy < cH; ++cy)
				{
					const double ly = siting.CodedToLumaY(static_cast<double>(cy), 2);
					for (int cx = 0; cx < cW; ++cx)
					{
						const double lx = siting.CodedToLumaX(static_cast<double>(cx), 2);
						masterCb.at(cx, cy) = sampleAsymCbAtLuma(lx - panX, ly - panY);
						masterCr.at(cx, cy) = sampleAsymCrAtLuma(lx - panX, ly - panY);
						prevCbBase.at(cx, cy) = sampleAsymCbAtLuma(lx, ly);
						prevCrBase.at(cx, cy) = sampleAsymCrAtLuma(lx, ly);
						nextCbBase.at(cx, cy) = sampleAsymCbAtLuma(lx - 2.0 * panX, ly - 2.0 * panY);
						nextCrBase.at(cx, cy) = sampleAsymCrAtLuma(lx - 2.0 * panX, ly - 2.0 * panY);

						// Orthogonal / opposite-sign compression bias on Cb (varies with cy) vs Cr (varies with cx):
						const double errCb = -4.5 * std::cos(2.0 * kPi * cy / 24.0) - 2.0 * std::cos(2.0 * kPi * cx / 3.5);
						const double errCr = +4.5 * std::sin(2.0 * kPi * cx / 24.0) + 2.0 * std::sin(2.0 * kPi * cy / 3.5);
						curCb.at(cx, cy) = masterCb.at(cx, cy) + errCb;
						curCr.at(cx, cy) = masterCr.at(cx, cy) + errCr;
					}
				}
				const TdV2Plane prevCb = addSmallRefDither(prevCbBase, 20114u);
				const TdV2Plane prevCr = addSmallRefDither(prevCrBase, 20115u);
				const TdV2Plane nextCb = addSmallRefDither(nextCbBase, 20116u);
				const TdV2Plane nextCr = addSmallRefDither(nextCrBase, 20117u);
				const TdV2Plane ancCb  = addSmallRefDither(masterCb, 20118u);
				const TdV2Plane ancCr  = addSmallRefDither(masterCr, 20119u);

				ChromaEngineGuard sharedChromaGuard(ctx.gpu, MakePreset(Preset::Reference, Mode::On));
				GpuEngineGuard sharedLumaForChroma(ctx.gpu, MakePreset(Preset::Reference, Mode::On));
				constexpr double kChromaParityTol = 2e-3;
				// P-TD C3 item 3 / P-TD2 D2-tol: the underived 5e-3 lean parity literal is replaced by the OD-26 derived FP32
				// bound (DerivedChromaFp32ParityBound above) on this fixture's value range, 4:2:0 coded (cSub 2 x 2), at the
				// run's K and pooling config. OD-26 quotes ~4.0e-3 codes for 4:2:0, i.e. a tightening of the old 5e-3.
				// Negative control (Rule 14): a CPU lean run with the prev reference shifted by 100 x bound must leave the bar.
				const ChromaPlaneStats leanFixtureStats = ChromaStatsOf({ &curCb, &curCr, &prevCb, &prevCr, &nextCb, &nextCr, &ancCb, &ancCr });
				auto leanReuseParityTol = [&](int k, const Config& cfgK) -> double
				{
					return DerivedChromaFp32ParityBound(k, leanFixtureStats, ChromaPooledCellSamples(cfgK, 2, 2));
				};

				OwnedTex tRecUv(ctx.gpu), tCleanUv(ctx.gpu), tPrevUv(ctx.gpu), tNextUv(ctx.gpu), tAncUv(ctx.gpu);
				OwnedTex tOutCodedDelta(ctx.gpu), tOutDelivUv(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRecUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tCleanUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tPrevUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tNextUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tAncUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutCodedDelta.tex, cW, cH, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutDelivUv.tex, cW, cH, fmtRGBA32, true, true, false, true));
				Assert::IsTrue(uploadPackedUvRG32F(tCleanUv.tex, curCb, curCr));
				Assert::IsTrue(uploadPackedUvRG32F(tPrevUv.tex, prevCb, prevCr));
				Assert::IsTrue(uploadPackedUvRG32F(tNextUv.tex, nextCb, nextCr));
				Assert::IsTrue(uploadPackedUvRG32F(tAncUv.tex, ancCb, ancCr));

				auto seedChromaAnchorCpuAndGpu = [&](TdV2ChromaEngine& cpuCh, uint64_t seedSeq)
				{
					ChromaProcessInput cSeed{};
					cSeed.seq = seedSeq;
					cSeed.deliveredFormat = DeliveredChromaFormat::Yuv420;
					cSeed.codedSubsampling = ChromaSubsampling::Yuv420;
					cSeed.siting = siting;
					cSeed.lumaW = lumaW;
					cSeed.lumaH = lumaH;
					cSeed.activeRect = fullLuma;
					cSeed.receivedCb = ancCb;
					cSeed.receivedCr = ancCr;
					cSeed.cleanCb = ancCb;
					cSeed.cleanCr = ancCr;
					cSeed.hasCleanSplit = true;
					cSeed.isAnchorFrame = true;
					cSeed.enableCarriedCfl = false;
					(void)cpuCh.ProcessFrame(cSeed, nullptr);

					ChromaGpuInput gSeed{};
					gSeed.seq = seedSeq;
					gSeed.lumaW = lumaW;
					gSeed.lumaH = lumaH;
					gSeed.deliveredFormat = DeliveredChromaFormat::Yuv420;
					gSeed.codedSubsampling = ChromaSubsampling::Yuv420;
					gSeed.siting = siting;
					gSeed.activeRect = fullLuma;
					gSeed.receivedTex = tAncUv.tex;
					gSeed.cleanUvTex = tAncUv.tex;
					gSeed.hasCleanSplit = true;
					gSeed.isAnchorFrame = true;
					ChromaGpuOutput gSeedOut{};
					gSeedOut.outCodedDeltaTex = tOutCodedDelta.tex;
					gSeedOut.outDeliveredUvTex = tOutDelivUv.tex;
					Assert::IsTrue(sharedChromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gSeed, gSeedOut, nullptr, nullptr));
					Assert::IsTrue(sharedChromaGuard.engine.HasChromaAnchor(), L"K=3 chroma anchor seed failed");
				};

				// 1. reuseLumaWeights = OFF across K = 1, 2, 3 (`c3Hdr[0, 4, 8]`) and enableSmoothLayer4Guard ON vs OFF
				TdV2Plane k2OffSmoothCb, k2OffSmoothCr, k2OffNoSmoothCb, k2OffNoSmoothCr;
				for (int refK : { 1, 2, 3 })
				{
					for (bool smoothL4 : { true, false })
					{
						Config cCfg = MakePreset(Preset::Reference, Mode::On);
						cCfg.enableLongAnchor = false;
						cCfg.enableA2eEmpiricalPrior = false;
						cCfg.chromaReuseLumaWeights = false;
						cCfg.enableLeanChromaLumaReuse = false;
						cCfg.enableSmoothLayer4Guard = smoothL4;
						cCfg.enableAnchoredCarry = (refK == 3);
						cCfg.enableDpbDetailBankV2 = (refK == 3);
						cCfg.enableDpbKalmanAccum = false;
						cCfg.enableDpbAgreementVoter = false;
						cCfg.enableDpbNeighborhoodEnvelopeClamp = false;

						TdV2Plane noisyRecCb = curCb;
						std::mt19937 gRng(2199u);
						std::normal_distribution<double> gOwn(0.0, 1.2);
						for (size_t i = 0; i < noisyRecCb.v.size(); ++i)
							noisyRecCb.v[i] += gOwn(gRng);
						Assert::IsTrue(uploadPackedUvRG32F(tRecUv.tex, noisyRecCb, curCr));

						TdV2ChromaEngine cpuCh(cCfg);
						sharedChromaGuard.engine.SetConfig(cCfg);
						sharedChromaGuard.engine.Reset();
						const uint64_t seedSeq = static_cast<uint64_t>(2100 + (smoothL4 ? 1 : 0));
						if (refK == 3)
							seedChromaAnchorCpuAndGpu(cpuCh, seedSeq);

						ChromaProcessInput cIn{};
						cIn.seq = (refK == 3) ? (seedSeq + 1u) : static_cast<uint64_t>(2110 + refK * 10 + (smoothL4 ? 1 : 0));
						cIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
						cIn.codedSubsampling = ChromaSubsampling::Yuv420;
						cIn.siting = siting;
						cIn.lumaW = lumaW;
						cIn.lumaH = lumaH;
						cIn.activeRect = fullLuma;
						cIn.receivedCb = noisyRecCb;
						cIn.receivedCr = curCr;
						cIn.cleanCb = curCb;
						cIn.cleanCr = curCr;
						cIn.hasCleanSplit = true;
						cIn.prevPeak = { &prevCb, &prevCr, &prevMf, false };
						if (refK >= 2)
							cIn.nextPeak = { &nextCb, &nextCr, &nextMf, false };
						if (refK == 3)
						{
							cIn.enableAnchorCanvasRef = true;
							cIn.enableCarriedCfl = false;
							cIn.hasAnchorReadMotion = true;
							cIn.anchorReadMotion = zeroMf;
						}
						cIn.hasStepPrior = true;
						cIn.estimatedStepDelta = 40.0;
						cIn.retainedGrainVarCb.assign(static_cast<size_t>(cw * ch), 18.0);
						cIn.retainedGrainVarCr.assign(static_cast<size_t>(cw * ch), 0.0);

						const ChromaProcessResult cpuRes = cpuCh.ProcessFrame(cIn, nullptr);

						ChromaGpuInput gIn{};
						gIn.seq = cIn.seq;
						gIn.lumaW = lumaW;
						gIn.lumaH = lumaH;
						gIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
						gIn.codedSubsampling = ChromaSubsampling::Yuv420;
						gIn.siting = siting;
						gIn.activeRect = fullLuma;
						gIn.receivedTex = tRecUv.tex;
						gIn.cleanUvTex = tCleanUv.tex;
						gIn.hasCleanSplit = true;
						gIn.prevPeak = { tPrevUv.tex, &prevMf, false };
						if (refK >= 2)
							gIn.nextPeak = { tNextUv.tex, &nextMf, false };
						if (refK == 3)
						{
							gIn.hasAnchorMotion = true;
							gIn.anchorLumaMotion = &zeroMf;
						}
						gIn.hasStepPrior = true;
						gIn.estimatedStepDelta = 40.0;
						gIn.retainedGrainVarCb = cIn.retainedGrainVarCb;
						gIn.retainedGrainVarCr = cIn.retainedGrainVarCr;

						ChromaGpuOutput gOut{};
						gOut.outCodedDeltaTex = tOutCodedDelta.tex;
						gOut.outDeliveredUvTex = tOutDelivUv.tex;
						gOut.readbackCellDiagnostics = true;
						Assert::IsTrue(sharedChromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gIn, gOut, nullptr, nullptr));
						Assert::IsTrue(gOut.succeeded && !gOut.usedLeanLumaReuse);
						Assert::AreEqual(static_cast<size_t>(refK), cpuRes.activeRefCount);
						Assert::AreEqual(static_cast<size_t>(refK), gOut.activeRefCount);

						TdV2Plane gOutCb, gOutCr;
						Assert::IsTrue(downloadDeliveredUvRGBA32F(tOutDelivUv.tex, cW, cH, gOutCb, gOutCr));
						if (refK <= 2)
						{
							Assert::IsTrue(MaxAbsDiffFull(gOutCb, cpuRes.outputCb) <= kChromaParityTol,
								FormatMsg("Chroma reuseOFF K=%.0f outputCb |GPU-CPU|=%.6f > 2e-3",
									static_cast<double>(refK), MaxAbsDiffFull(gOutCb, cpuRes.outputCb)).c_str());
							Assert::IsTrue(MaxAbsDiffFull(gOutCr, cpuRes.outputCr) <= kChromaParityTol,
								FormatMsg("Chroma reuseOFF K=%.0f outputCr |GPU-CPU|=%.6f > 2e-3",
									static_cast<double>(refK), MaxAbsDiffFull(gOutCr, cpuRes.outputCr)).c_str());
							if (refK == 2)
							{
								if (smoothL4) { k2OffSmoothCb = gOutCb; k2OffSmoothCr = gOutCr; }
								else          { k2OffNoSmoothCb = gOutCb; k2OffNoSmoothCr = gOutCr; }
							}
						}
						else
						{
							// P-TD2 D1: the former skip reason ("GPU coded-grid anchor vs CPU 4:4:4 canvas") was wrong. With
							// TopLeftType2 the canvas reproduces the coded anchor 1:1 at zero motion (P6 tests writer,
							// TdV2P6OracleTests.cpp test 1); the real K=3 difference was the CPU-only CHR-HIGH-4 anchor held-out
							// veto (TdV2Chroma.cpp mid-band NCC + coarse mean test), which blue D1 adds to the GPU. K=3 parity is
							// now asserted at the OD-26 derived bound for K=3 (RED until blue D1 lands, when this anchor trips the
							// veto in any cell). Kept: finite output and a non-vacuous slot-2 shift vs K=2.
							const ChromaPlaneStats k3Stats = ChromaStatsOf({ &noisyRecCb, &curCb, &curCr, &prevCb, &prevCr,
								&nextCb, &nextCr, &ancCb, &ancCr });
							const double k3Tol = DerivedChromaFp32ParityBound(3, k3Stats, ChromaPooledCellSamples(cCfg, 2, 2));
							Assert::IsTrue(MaxAbsDiffFull(gOutCb, cpuRes.outputCb) <= k3Tol && MaxAbsDiffFull(gOutCr, cpuRes.outputCr) <= k3Tol,
								FormatMsg("Chroma reuseOFF K=3 |GPU-CPU| Cb=%.6f Cr=%.6f > derived K=3 bound %.6f",
									MaxAbsDiffFull(gOutCb, cpuRes.outputCb), MaxAbsDiffFull(gOutCr, cpuRes.outputCr), k3Tol).c_str());
							AssertAllFinitePlane(gOutCb, L"Chroma reuseOFF K=3 outputCb non-finite");
							AssertAllFinitePlane(gOutCr, L"Chroma reuseOFF K=3 outputCr non-finite");
							const TdV2Plane& k2Cb = smoothL4 ? k2OffSmoothCb : k2OffNoSmoothCb;
							const TdV2Plane& k2Cr = smoothL4 ? k2OffSmoothCr : k2OffNoSmoothCr;
							Assert::IsTrue(MaxAbsDiffFull(gOutCb, k2Cb) > 1e-3 || MaxAbsDiffFull(gOutCr, k2Cr) > 1e-3,
								L"Chroma reuseOFF K=3 slot-2 anchor branch must genuinely shift output vs K=2");
						}
					}
				}

				// 2. reuseLumaWeights = ON (Non-Lean vs Lean) across K = 1, 2, 3 (`c3Hdr[1, 3, 5, 7, 9, 11]`) + Cb/Cr Swap Negative Control
				Assert::IsTrue(uploadPackedUvRG32F(tRecUv.tex, curCb, curCr));
				TdV2Plane k2NonLeanCb, k2NonLeanCr, k2LeanCb, k2LeanCr;
				double k2LeanMseCb = 0.0, k2LeanMseCr = 0.0;
				for (int refK : { 1, 2, 3 })
				{
					Config baseCfg = MakePreset(Preset::Reference, Mode::On);
					baseCfg.enableLongAnchor = false;
					baseCfg.enableCarryForward = false;
					baseCfg.enableA2eEmpiricalPrior = false;
					baseCfg.chromaReuseLumaWeights = true;
					baseCfg.enableLeanChromaLumaReuse = false;
					baseCfg.enableAnchoredCarry = (refK == 3);
					baseCfg.enableDpbDetailBankV2 = (refK == 3);
					baseCfg.enableDpbKalmanAccum = false;
					baseCfg.enableDpbAgreementVoter = false;
					baseCfg.enableDpbNeighborhoodEnvelopeClamp = false;

					TdV2ReferenceEngine cpuLuma(baseCfg);
					Config lumaExportCfg = baseCfg;
					lumaExportCfg.enableLeanChromaLumaReuse = true; // Export LastLumaMotionGateTex() for part (b) Lean Chroma
					sharedLumaForChroma.engine.SetConfig(lumaExportCfg);
					sharedLumaForChroma.engine.ResetCarry(ctx.gpu);

					if (refK == 3)
					{
						FrameProcessInput lSeed{};
						lSeed.seq = 2206u;
						lSeed.receivedY = ancRefY;
						lSeed.cleanY = ancRefY;
						lSeed.hasCleanSplit = true;
						lSeed.activeRect = fullLuma;
						lSeed.isConfirmedPeak = true;
						(void)cpuLuma.ProcessFrame(lSeed, nullptr);
						Assert::IsTrue(sharedLumaForChroma.engine.ProcessFrame(ctx.gpu, ctx.dispatch, lSeed, nullptr, nullptr).succeeded);

						// Advance anchorAgeFrames_ to 2 sequentially (2206 -> 2207 -> 2208) so DPB bank enters refSpecs!
						FrameProcessInput lStep{};
						lStep.seq = 2207u;
						lStep.receivedY = curY;
						lStep.cleanY = curY;
						lStep.hasCleanSplit = true;
						lStep.activeRect = fullLuma;
						(void)cpuLuma.ProcessFrame(lStep, nullptr);
						Assert::IsTrue(sharedLumaForChroma.engine.ProcessFrame(ctx.gpu, ctx.dispatch, lStep, nullptr, nullptr).succeeded);
					}

					FrameProcessInput lIn{};
					lIn.seq = static_cast<uint64_t>(2205 + refK);
					lIn.receivedY = curY;
					lIn.cleanY = curY;
					lIn.hasCleanSplit = true;
					lIn.activeRect = fullLuma;
					lIn.prevPeak = { &prevRefY, &prevMf, false };
					if (refK >= 2)
						lIn.nextPeak = { &nextRefY, &nextMf, false };
					if (refK == 3)
					{
						lIn.hasAnchorComposedMotion = true;
						lIn.anchorComposedMotion = zeroMf;
					}
					lIn.hasStepPrior = true;
					lIn.estimatedStepDelta = 40.0;

					const FrameProcessResult cpuLumaRes = cpuLuma.ProcessFrame(lIn, nullptr);
					const GpuProcessResult gpuLumaRes = sharedLumaForChroma.engine.ProcessFrame(ctx.gpu, ctx.dispatch, lIn, nullptr, nullptr);
					Assert::IsTrue(gpuLumaRes.succeeded);
					Assert::AreEqual(static_cast<size_t>(refK), cpuLumaRes.activeRefCount);
					Assert::AreEqual(static_cast<size_t>(refK), gpuLumaRes.activeRefCount);
					Assert::IsNotNull(sharedLumaForChroma.engine.LastLumaCellWeightsTex());
					Assert::IsNotNull(sharedLumaForChroma.engine.LastLumaCellDiagCTex());
					Assert::IsNotNull(sharedLumaForChroma.engine.LastLumaMotionGateTex());

					RefRole gpuRoles[kMaxBlendRefs] = {
						static_cast<RefRole>(sharedLumaForChroma.engine.LastLumaRefRole(0)),
						static_cast<RefRole>(sharedLumaForChroma.engine.LastLumaRefRole(1)),
						static_cast<RefRole>(sharedLumaForChroma.engine.LastLumaRefRole(2)),
						RefRole::Carry
					};

					// (a) Non-lean reuseLumaWeights = ON (TD_CH_REUSE_LUMA == 1, TD_CH_LEAN_REUSE == 0)
					TdV2ChromaEngine cpuChReuse(baseCfg);
					sharedChromaGuard.engine.SetConfig(baseCfg);
					sharedChromaGuard.engine.Reset();
					if (refK == 3)
						seedChromaAnchorCpuAndGpu(cpuChReuse, 2210u);

					ChromaProcessInput cInNonLean{};
					cInNonLean.seq = (refK == 3) ? 2211u : static_cast<uint64_t>(2215 + refK);
					cInNonLean.deliveredFormat = DeliveredChromaFormat::Yuv420;
					cInNonLean.codedSubsampling = ChromaSubsampling::Yuv420;
					cInNonLean.siting = siting;
					cInNonLean.lumaW = lumaW;
					cInNonLean.lumaH = lumaH;
					cInNonLean.activeRect = fullLuma;
					cInNonLean.receivedCb = curCb;
					cInNonLean.receivedCr = curCr;
					cInNonLean.cleanCb = curCb;
					cInNonLean.cleanCr = curCr;
					cInNonLean.hasCleanSplit = true;
					cInNonLean.prevPeak = { &prevCb, &prevCr, &prevMf, false };
					if (refK >= 2)
						cInNonLean.nextPeak = { &nextCb, &nextCr, &nextMf, false };
					if (refK == 3)
					{
						cInNonLean.enableAnchorCanvasRef = true;
						cInNonLean.enableCarriedCfl = false;
						cInNonLean.hasAnchorReadMotion = true;
						cInNonLean.anchorReadMotion = zeroMf;
					}
					cInNonLean.hasStepPrior = true;
					cInNonLean.estimatedStepDelta = 40.0;
					cInNonLean.lumaCellWeights = &cpuLumaRes.lumaCellWeights;
					cInNonLean.lumaRefRoles = cpuLumaRes.lumaRefRoles;
					cInNonLean.lumaActiveRefCount = cpuLumaRes.lumaActiveRefCount;

					const ChromaProcessResult cpuReuseRes = cpuChReuse.ProcessFrame(cInNonLean, nullptr);
					Assert::AreEqual(static_cast<size_t>(refK), cpuReuseRes.activeRefCount);

					ChromaGpuInput nonLeanGpuIn{};
					nonLeanGpuIn.seq = cInNonLean.seq;
					nonLeanGpuIn.lumaW = lumaW;
					nonLeanGpuIn.lumaH = lumaH;
					nonLeanGpuIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
					nonLeanGpuIn.codedSubsampling = ChromaSubsampling::Yuv420;
					nonLeanGpuIn.siting = siting;
					nonLeanGpuIn.activeRect = fullLuma;
					nonLeanGpuIn.receivedTex = tRecUv.tex;
					nonLeanGpuIn.cleanUvTex = tCleanUv.tex;
					nonLeanGpuIn.hasCleanSplit = true;
					nonLeanGpuIn.prevPeak = { tPrevUv.tex, &prevMf, false };
					if (refK >= 2)
						nonLeanGpuIn.nextPeak = { tNextUv.tex, &nextMf, false };
					if (refK == 3)
					{
						nonLeanGpuIn.hasAnchorMotion = true;
						nonLeanGpuIn.anchorLumaMotion = &zeroMf;
					}
					nonLeanGpuIn.hasStepPrior = true;
					nonLeanGpuIn.estimatedStepDelta = 40.0;
					nonLeanGpuIn.lumaCellWeightsTex = sharedLumaForChroma.engine.LastLumaCellWeightsTex();
					nonLeanGpuIn.lumaRefRoles = gpuRoles;
					nonLeanGpuIn.lumaActiveRefCount = sharedLumaForChroma.engine.LastLumaActiveRefCount();

					ChromaGpuOutput nonLeanGpuOut{};
					nonLeanGpuOut.outCodedDeltaTex = tOutCodedDelta.tex;
					nonLeanGpuOut.outDeliveredUvTex = tOutDelivUv.tex;
					nonLeanGpuOut.readbackCellDiagnostics = true;
					Assert::IsTrue(sharedChromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, nonLeanGpuIn, nonLeanGpuOut, nullptr, nullptr));
					Assert::IsTrue(nonLeanGpuOut.succeeded && !nonLeanGpuOut.usedLeanLumaReuse);
					Assert::AreEqual(static_cast<size_t>(refK), nonLeanGpuOut.activeRefCount);

					TdV2Plane nonLeanOutCb, nonLeanOutCr;
					Assert::IsTrue(downloadDeliveredUvRGBA32F(tOutDelivUv.tex, cW, cH, nonLeanOutCb, nonLeanOutCr));
					if (refK <= 2)
					{
						Assert::IsTrue(MaxAbsDiffFull(nonLeanOutCb, cpuReuseRes.outputCb) <= kChromaParityTol,
							FormatMsg("Chroma non-lean reuseLumaWeights K=%.0f outputCb |GPU-CPU|=%.6f > 5e-3",
								static_cast<double>(refK), MaxAbsDiffFull(nonLeanOutCb, cpuReuseRes.outputCb)).c_str());
						Assert::IsTrue(MaxAbsDiffFull(nonLeanOutCr, cpuReuseRes.outputCr) <= kChromaParityTol,
							FormatMsg("Chroma non-lean reuseLumaWeights K=%.0f outputCr |GPU-CPU|=%.6f > 5e-3",
								static_cast<double>(refK), MaxAbsDiffFull(nonLeanOutCr, cpuReuseRes.outputCr)).c_str());
						if (refK == 2)
						{
							k2NonLeanCb = nonLeanOutCb;
							k2NonLeanCr = nonLeanOutCr;
						}
					}
					else
					{
						// P-TD2 D1 (see the reuseOFF K=3 branch above): the canvas/coded-grid skip reason was wrong; the K=3
						// difference was the CPU-only CHR-HIGH-4 veto. Parity at the OD-26 derived K=3 bound (RED until blue D1).
						const double k3Tol = leanReuseParityTol(3, baseCfg);
						Assert::IsTrue(MaxAbsDiffFull(nonLeanOutCb, cpuReuseRes.outputCb) <= k3Tol &&
						               MaxAbsDiffFull(nonLeanOutCr, cpuReuseRes.outputCr) <= k3Tol,
							FormatMsg("Chroma non-lean reuse K=3 |GPU-CPU| Cb=%.6f Cr=%.6f > derived K=3 bound %.6f",
								MaxAbsDiffFull(nonLeanOutCb, cpuReuseRes.outputCb), MaxAbsDiffFull(nonLeanOutCr, cpuReuseRes.outputCr), k3Tol).c_str());
						AssertAllFinitePlane(nonLeanOutCb, L"Chroma non-lean reuseLumaWeights K=3 outputCb non-finite");
						AssertAllFinitePlane(nonLeanOutCr, L"Chroma non-lean reuseLumaWeights K=3 outputCr non-finite");
						Assert::IsTrue(MaxAbsDiffFull(nonLeanOutCb, k2NonLeanCb) > 1e-3 || MaxAbsDiffFull(nonLeanOutCr, k2NonLeanCr) > 1e-3,
							L"Chroma non-lean K=3 slot-2 anchor branch must genuinely shift output vs K=2");
					}

					// (b) Lean reuseLumaWeights = ON (TD_CH_REUSE_LUMA == 1, TD_CH_LEAN_REUSE == 1) on SAME sharedChromaGuard!
					// Audit A-1 / B-1: verify GPU-vs-CPU parity (derived OD-26 bound) WITH enablePerCornerHuber = true against
					// CPU SC-12 lumaCellDiagC oracle (including explicit wSlot != k slot remapping at K=2 and K=3 Carry shift).
					Config leanCfg = baseCfg;
					leanCfg.enableLeanChromaLumaReuse = true;
					TdV2ChromaEngine cpuChLean(leanCfg);
					sharedChromaGuard.engine.SetConfig(leanCfg);
					sharedChromaGuard.engine.Reset();
					if (refK == 3)
						seedChromaAnchorCpuAndGpu(cpuChLean, 2220u);

					ChromaProcessInput cInLean = cInNonLean;
					cInLean.seq = (refK == 3) ? 2221u : static_cast<uint64_t>(2225 + refK);
					cInLean.lumaCellDiagC = &cpuLumaRes.lumaCellDiagC;
					const ChromaProcessResult cpuLeanRes = cpuChLean.ProcessFrame(cInLean, nullptr);
					Assert::AreEqual(static_cast<size_t>(refK), cpuLeanRes.activeRefCount);

					ChromaGpuInput leanIn = nonLeanGpuIn;
					leanIn.seq = cInLean.seq;
					leanIn.lumaCellDiagCTex = sharedLumaForChroma.engine.LastLumaCellDiagCTex();
					leanIn.lumaMotionGateTex = sharedLumaForChroma.engine.LastLumaMotionGateTex();

					ChromaGpuOutput leanOut{};
					leanOut.outCodedDeltaTex = tOutCodedDelta.tex;
					leanOut.outDeliveredUvTex = tOutDelivUv.tex;
					leanOut.readbackCellDiagnostics = true;

					Assert::IsTrue(sharedChromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, leanIn, leanOut, nullptr, nullptr),
						L"Chroma lean reuseLumaWeights ProcessChromaGpu failed");
					Assert::IsTrue(leanOut.succeeded && leanOut.usedLeanLumaReuse && leanOut.reusedLumaMotionGate,
						L"Lean chroma reuse must activate usedLeanLumaReuse and reusedLumaMotionGate");
					Assert::AreEqual(static_cast<size_t>(refK), leanOut.activeRefCount);

					TdV2Plane leanDeltaCb, leanDeltaCr, leanOutCb, leanOutCr;
					Assert::IsTrue(downloadPackedUvRG32F(tOutCodedDelta.tex, cW, cH, leanDeltaCb, leanDeltaCr));
					Assert::IsTrue(downloadDeliveredUvRGBA32F(tOutDelivUv.tex, cW, cH, leanOutCb, leanOutCr));
					AssertAllFinitePlane(leanOutCb, L"Lean reuse outCb non-finite");
					AssertAllFinitePlane(leanOutCr, L"Lean reuse outCr non-finite");

					const double leanTol = leanReuseParityTol(refK, leanCfg);
					if (refK <= 2)
					{
						Assert::IsTrue(MaxAbsDiffFull(leanOutCb, cpuLeanRes.outputCb) <= leanTol,
							FormatMsg("Lean reuse (Huber=ON) K=%.0f outCb |GPU-CPU|=%.6f > derived %.6f",
								static_cast<double>(refK), MaxAbsDiffFull(leanOutCb, cpuLeanRes.outputCb), leanTol).c_str());
						Assert::IsTrue(MaxAbsDiffFull(leanOutCr, cpuLeanRes.outputCr) <= leanTol,
							FormatMsg("Lean reuse (Huber=ON) K=%.0f outCr |GPU-CPU|=%.6f > derived %.6f",
								static_cast<double>(refK), MaxAbsDiffFull(leanOutCr, cpuLeanRes.outputCr), leanTol).c_str());
						// D2-tol negative control: the same CPU lean engine fed a prev reference shifted by s = 100 x bound.
						// A constant shift moves only the L band (M = G_fine - G_base and H = x - G_fine cancel constants), so
						// the CPU output moves by w_L,prev * s per cell; with s^2 far below the lean Huber knee (9 diagC) the
						// taper stays 1, and any cell with w_L,prev > 1 % leaves the bar. Proves the bar sees a real change.
						const double tolShift = 100.0 * leanTol;
						TdV2Plane prevCbShift = prevCb;
						for (double& v : prevCbShift.v)
							v += tolShift;
						ChromaProcessInput cInShift = cInLean;
						cInShift.seq = static_cast<uint64_t>(2235 + refK);
						cInShift.prevPeak = { &prevCbShift, &prevCr, &prevMf, false };
						TdV2ChromaEngine cpuChShift(leanCfg);
						const ChromaProcessResult cpuShiftRes = cpuChShift.ProcessFrame(cInShift, nullptr);
						Assert::IsTrue(MaxAbsDiffFull(leanOutCb, cpuShiftRes.outputCb) > leanTol,
							FormatMsg("D2-tol negative control K=%.0f: shifted-prev CPU |GPU-CPU| Cb=%.6f must exceed %.6f",
								static_cast<double>(refK), MaxAbsDiffFull(leanOutCb, cpuShiftRes.outputCb), leanTol).c_str());
						if (refK == 2)
						{
							k2LeanCb = leanOutCb;
							k2LeanCr = leanOutCr;

							// Explicit wSlot != k Huber slot-remapping proof (Audit B-1): swap lumaRefRoles
							// ({NextPeak, PrevPeak}) while keeping Chroma refs {PrevPeak, NextPeak} so BOTH slots
							// remap (wSlot = 1 - k, dSlot = wSlot) with enablePerCornerHuber = true!
							RefRole swappedRoles[kMaxBlendRefs] = { RefRole::NextPeak, RefRole::PrevPeak, RefRole::Carry, RefRole::Carry };
							ChromaProcessInput cInRemap = cInLean;
							cInRemap.seq = 2240u;
							cInRemap.lumaRefRoles = swappedRoles;
							TdV2ChromaEngine cpuChRemap(leanCfg);
							const ChromaProcessResult cpuRemapRes = cpuChRemap.ProcessFrame(cInRemap, nullptr);

							ChromaGpuInput gpuInRemap = leanIn;
							gpuInRemap.seq = 2240u;
							gpuInRemap.lumaRefRoles = swappedRoles;
							ChromaGpuOutput gpuOutRemap{};
							gpuOutRemap.outCodedDeltaTex = tOutCodedDelta.tex;
							gpuOutRemap.outDeliveredUvTex = tOutDelivUv.tex;
							sharedChromaGuard.engine.Reset();
							Assert::IsTrue(sharedChromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gpuInRemap, gpuOutRemap, nullptr, nullptr));
							Assert::IsTrue(gpuOutRemap.succeeded && gpuOutRemap.usedLeanLumaReuse);
							TdV2Plane remapOutCb, remapOutCr;
							Assert::IsTrue(downloadDeliveredUvRGBA32F(tOutDelivUv.tex, cW, cH, remapOutCb, remapOutCr));
							Assert::IsTrue(MaxAbsDiffFull(remapOutCb, cpuRemapRes.outputCb) <= leanTol,
								FormatMsg("Lean reuse remapped wSlot!=k (Huber=ON) outCb |GPU-CPU|=%.6f > derived %.6f",
									MaxAbsDiffFull(remapOutCb, cpuRemapRes.outputCb), leanTol).c_str());
							Assert::IsTrue(MaxAbsDiffFull(remapOutCr, cpuRemapRes.outputCr) <= leanTol,
								FormatMsg("Lean reuse remapped wSlot!=k (Huber=ON) outCr |GPU-CPU|=%.6f > derived %.6f",
									MaxAbsDiffFull(remapOutCr, cpuRemapRes.outputCr), leanTol).c_str());
						}
					}
					else
					{
						// P-TD2 D1 (see the reuseOFF K=3 branch above): the canvas/coded-grid skip reason was wrong; the K=3
						// difference was the CPU-only CHR-HIGH-4 veto. GPU lean vs the (mirrored) CPU lean at the OD-26 derived
						// K=3 bound (RED until blue D1); non-vacuous slot-2 shift vs K=2 kept.
						Assert::IsTrue(MaxAbsDiffFull(leanOutCb, cpuLeanRes.outputCb) <= leanTol &&
						               MaxAbsDiffFull(leanOutCr, cpuLeanRes.outputCr) <= leanTol,
							FormatMsg("Lean reuse K=3 |GPU-CPU| Cb=%.6f Cr=%.6f > derived K=3 bound %.6f",
								MaxAbsDiffFull(leanOutCb, cpuLeanRes.outputCb), MaxAbsDiffFull(leanOutCr, cpuLeanRes.outputCr), leanTol).c_str());
						Assert::IsTrue(MaxAbsDiffFull(leanOutCb, k2LeanCb) > 1e-3 || MaxAbsDiffFull(leanOutCr, k2LeanCr) > 1e-3,
							L"Lean reuse K=3 slot-2 anchor branch must genuinely shift output vs K=2");
					}

					// ---- MANDATORY IN-TEST NEGATIVE CONTROL (Rule 3): Prove Cb & Cr are NEVER swapped or aliased! ----
					const ActiveRect interiorCoded{ 4, 4, cW - 4, cH - 4 };
					Assert::IsTrue(MaxAbsDiffRect(leanDeltaCb, leanDeltaCr, interiorCoded) > 4.0,
						L"Negative control setup: Cb and Cr deltas must be strongly asymmetric (> 4.0 codes)");

					const double noopMseCb = PlaneMse(curCb, masterCb, interiorCoded);
					const double noopMseCr = PlaneMse(curCr, masterCr, interiorCoded);
					const double cpuLeanMseCb = PlaneMse(cpuLeanRes.outputCb, masterCb, interiorCoded);
					const double cpuLeanMseCr = PlaneMse(cpuLeanRes.outputCr, masterCr, interiorCoded);
					const double actualMseCb = PlaneMse(leanOutCb, masterCb, interiorCoded);
					const double actualMseCr = PlaneMse(leanOutCr, masterCr, interiorCoded);
					if (refK <= 2)
					{
						// P-TD C3 item 2 / P-TD2 D2-lean (OD-10): derived lean quality bar against an INDEPENDENT anchor.
						// The former "MSE <= 1.01 * cpuLean + 1e-3" compared the GPU with a CPU rewritten to mirror lean
						// (265b1daef); it said nothing about lean being a good repair. Anchor: the untouched CPU NON-lean
						// engine (cpuReuseRes, enableLeanChromaLumaReuse = false, chroma's own cellDiagC / cellOwnErrU).
						// Predicted lean excess from the fixture's known error model, per cell and band, weights w over the
						// K refs: MSE(w) = (1 - sum w)^2 sigma_cur^2 + sum_k w_k^2 sigma_ref^2, sigma_ref^2 = 0.6^2 / 3 (ref
						// dither U(-0.6, 0.6)), sigma_cur^2 = the cell's mean square of the analytic errCb/errCr.
						// excess = max_b mean_cells(MSE(w_lean) - MSE(w_nonlean)), computed from the weight arrays actually
						// handed to each engine. Both modes take the luma role-mapped cell weights (TdV2Chroma.cpp reuseLumaW
						// block; GPU: the same LastLumaCellWeightsTex), so the excess is 0 by construction: lean changes only
						// diagC / cellOwnErrU (Huber taper, U3 bound), and that difference is exactly what this bar tests.
						// Sampling term: 3-sigma error of an MSE estimate over N interior coded px (chi-square, sd sqrt(2/N)).
						// Bar: leanMse <= nonLeanMse + excess + 3 sqrt(2 / N) nonLeanMse. GPU-vs-mirrored-CPU parity stays above.
						Assert::IsTrue(cInLean.lumaCellWeights == cInNonLean.lumaCellWeights,
							L"D2-lean premise: lean and non-lean must be handed the same luma cell weights");
						const double nInterior = static_cast<double>(interiorCoded.Width()) * static_cast<double>(interiorCoded.Height());
						const double sampleRel = 3.0 * std::sqrt(2.0 / nInterior);
						const double refErrVar = 0.6 * 0.6 / 3.0;
						const double excessCb = PredictedWeightModelExcess(*cInLean.lumaCellWeights, *cInNonLean.lumaCellWeights,
							refK, cw, ch, CellMeanSquareError(curCb, masterCb, siting, 2, 2, cellPx, cw, ch), refErrVar);
						const double excessCr = PredictedWeightModelExcess(*cInLean.lumaCellWeights, *cInNonLean.lumaCellWeights,
							refK, cw, ch, CellMeanSquareError(curCr, masterCr, siting, 2, 2, cellPx, cw, ch), refErrVar);
						const double nonLeanMseCb = PlaneMse(cpuReuseRes.outputCb, masterCb, interiorCoded);
						const double nonLeanMseCr = PlaneMse(cpuReuseRes.outputCr, masterCr, interiorCoded);
						const double barCb = nonLeanMseCb + excessCb + sampleRel * nonLeanMseCb;
						const double barCr = nonLeanMseCr + excessCr + sampleRel * nonLeanMseCr;
						Assert::IsTrue(actualMseCb <= barCb,
							FormatMsg("D2-lean K=%.0f: lean GPU MSE Cb %.4f > non-lean anchor bar %.4f (non-lean %.4f)",
								static_cast<double>(refK), actualMseCb, barCb, nonLeanMseCb).c_str());
						Assert::IsTrue(actualMseCr <= barCr,
							FormatMsg("D2-lean K=%.0f: lean GPU MSE Cr %.4f > non-lean anchor bar %.4f (non-lean %.4f)",
								static_cast<double>(refK), actualMseCr, barCr, nonLeanMseCr).c_str());
						// Sanity floor (kept): lean must repair at all.
						Assert::IsTrue(actualMseCb < noopMseCb && actualMseCr < noopMseCr,
							FormatMsg("Lean reuse K=%.0f MSE/CPU-lean Cb=%.3f Cr=%.3f",
								static_cast<double>(refK), actualMseCb / (cpuLeanMseCb + 1e-9), actualMseCr / (cpuLeanMseCr + 1e-9)).c_str());
						// Negative control (Rule 14): the production CPU lean engine fed a collapsed luma diagC (x 1e-9, at
						// or below kSolveNumericalFloor) tapers every corner to ~0 (HuberPixelTaper 9 diagC / d^2), i.e. a lean
						// that hardly repairs; it must violate the same bar.
						auto collapsedDiagC = cpuLumaRes.lumaCellDiagC;
						for (auto& band : collapsedDiagC)
						{
							for (auto& slot : band)
							{
								for (double& v : slot)
									v *= 1e-9;
							}
						}
						ChromaProcessInput cInBroken = cInLean;
						cInBroken.seq = static_cast<uint64_t>(2245 + refK);
						cInBroken.lumaCellDiagC = &collapsedDiagC;
						TdV2ChromaEngine cpuChBroken(leanCfg);
						const ChromaProcessResult brokenRes = cpuChBroken.ProcessFrame(cInBroken, nullptr);
						const double brokenMseCb = PlaneMse(brokenRes.outputCb, masterCb, interiorCoded);
						const double brokenMseCr = PlaneMse(brokenRes.outputCr, masterCr, interiorCoded);
						Assert::IsTrue(brokenMseCb > barCb || brokenMseCr > barCr,
							FormatMsg("D2-lean negative control K=%.0f: collapsed-diagC lean MSE Cb %.4f Cr %.4f must exceed bar Cb %.4f",
								static_cast<double>(refK), brokenMseCb, brokenMseCr, barCb).c_str());
						if (refK == 2)
						{
							k2LeanMseCb = actualMseCb;
							k2LeanMseCr = actualMseCr;
						}
					}
					else
					{
						// P-TD C3 item 4: the former "K=3 MSE <= 1.05 * K=2 MSE" bar is deleted (underived literal). K=3 adds
						// the coded-grid DPB anchor while K=2 has none; with the anchor geometry open (audit C4, separate
						// package) the two MSEs are not comparable. Kept: the no-op sanity floor; k2LeanMse* stays logged.
						Assert::IsTrue(actualMseCb < noopMseCb && actualMseCr < noopMseCr,
							FormatMsg("Lean reuse K=3 MSE/K2 Cb=%.3f Cr=%.3f",
								actualMseCb / (k2LeanMseCb + 1e-9), actualMseCr / (k2LeanMseCr + 1e-9)).c_str());
					}

					TdV2Plane swappedCb(cW, cH, 0.0), swappedCr(cW, cH, 0.0), aliasedCr(cW, cH, 0.0);
					for (size_t i = 0; i < swappedCb.v.size(); ++i)
					{
						swappedCb.v[i] = curCb.v[i] + leanDeltaCr.v[i];
						swappedCr.v[i] = curCr.v[i] + leanDeltaCb.v[i];
						aliasedCr.v[i] = curCr.v[i] + leanDeltaCb.v[i];
					}
					const double swapMseCb = PlaneMse(swappedCb, masterCb, interiorCoded);
					const double swapMseCr = PlaneMse(swappedCr, masterCr, interiorCoded);
					const double aliasMseCr = PlaneMse(aliasedCr, masterCr, interiorCoded);
					if (refK <= 2)
					{
						Assert::IsTrue(swapMseCb > 3.0 * actualMseCb && swapMseCr > 3.0 * actualMseCr && aliasMseCr > 3.0 * actualMseCr,
							L"Negative control: swapping or aliasing Cb/Cr deltas must severely degrade MSE (> 3x worse)");
					}
					else
					{
						// D1-vetoed K=3 zeroes the anchor slot on vetoed cells (convex weight w < 1): for orthogonal Cb/Cr
						// errors, swapping/aliasing forfeits the repair gain (noopMse - actualMse >= MeanSq(delta)) plus adds
						// the orthogonal channel's delta energy, so swapMse > actualMse + MeanSq(delta) holds strictly.
						const TdV2Plane zeroCoded(cW, cH, 0.0);
						const double deltaSqCb = PlaneMse(leanDeltaCb, zeroCoded, interiorCoded);
						const double deltaSqCr = PlaneMse(leanDeltaCr, zeroCoded, interiorCoded);
						Assert::IsTrue(deltaSqCb > 0.0 && deltaSqCr > 0.0,
							L"Negative control K=3: Cb/Cr repair delta energy must be strictly positive");
						Assert::IsTrue(swapMseCb > actualMseCb + deltaSqCb &&
						               swapMseCr > actualMseCr + deltaSqCr &&
						               aliasMseCr > actualMseCr + deltaSqCr,
							FormatMsg("Negative control K=3: swapping/aliasing Cb/Cr deltas must degrade MSE beyond actualMse+MeanSq(delta) "
								"(Cb %.3f vs %.3f, Cr %.3f vs %.3f)",
								swapMseCb, actualMseCb + deltaSqCb, swapMseCr, actualMseCr + deltaSqCr).c_str());
					}
				}

				// 3. HIGH-T1: `!canCacheSingle` multi-subtile Chroma `kPassChromaGuardPart2` (`Yuv444` 2x2 subtiles
				//    and `Yuv422` 1x2 subtiles) with `enableSmoothLayer4Guard = false` (`TD_CH_STORE_FINE_DIFF == 0`)
				//    AND active Layer-4 grain-guard add-back (`guardViolationCells >= 1u`)!
				for (DeliveredChromaFormat fmt : { DeliveredChromaFormat::Yuv444, DeliveredChromaFormat::Yuv422 })
				{
					const ChromaSubsampling sub = DeliveredSubsampling(fmt);
					const int subW = lumaW / SubsampleX(sub);
					const int subH = lumaH / SubsampleY(sub);
					TdV2Plane smoothPrevCb(subW, subH, 0.0), smoothPrevCr(subW, subH, 0.0);
					TdV2Plane smoothNextCb(subW, subH, 0.0), smoothNextCr(subW, subH, 0.0);
					TdV2Plane grainyCleanCb(subW, subH, 0.0), grainyCleanCr(subW, subH, 0.0);
					TdV2Plane grainyRecCb(subW, subH, 0.0), grainyRecCr(subW, subH, 0.0);

					std::mt19937 l4Rng(2280u + static_cast<uint32_t>(fmt));
					std::normal_distribution<double> leakDist(0.0, 5.5);
					std::normal_distribution<double> codeDist(0.0, 5.0);
					std::normal_distribution<double> ownDist(0.0, 1.5);
					for (int y = 0; y < subH; ++y)
					{
						for (int x = 0; x < subW; ++x)
						{
							const double sCb = 500.0 + 0.35 * static_cast<double>(x) + 0.25 * static_cast<double>(y);
							const double sCr = 520.0 - 0.30 * static_cast<double>(x) + 0.20 * static_cast<double>(y);
							smoothPrevCb.at(x, y) = sCb;
							smoothPrevCr.at(x, y) = sCr;
							smoothNextCb.at(x, y) = sCb;
							smoothNextCr.at(x, y) = sCr;
							grainyCleanCb.at(x, y) = sCb + leakDist(l4Rng) + codeDist(l4Rng);
							grainyCleanCr.at(x, y) = sCr + leakDist(l4Rng) + codeDist(l4Rng);
							grainyRecCb.at(x, y) = grainyCleanCb.at(x, y) + ownDist(l4Rng);
							grainyRecCr.at(x, y) = grainyCleanCr.at(x, y) + ownDist(l4Rng);
						}
					}

					for (bool smoothL4 : { false, true })
					{
						Config l4Cfg = MakePreset(Preset::Reference, Mode::On);
						l4Cfg.enableLongAnchor = false;
						l4Cfg.enableA2eEmpiricalPrior = false;
						l4Cfg.enableSmoothLayer4Guard = smoothL4;

						ChromaProcessInput l4In{};
						l4In.seq = static_cast<uint64_t>(2290 + static_cast<int>(fmt) * 2 + (smoothL4 ? 1 : 0));
						l4In.deliveredFormat = fmt;
						l4In.codedSubsampling = sub;
						l4In.siting = SitingSpec::Left();
						l4In.lumaW = lumaW;
						l4In.lumaH = lumaH;
						l4In.activeRect = fullLuma;
						l4In.receivedCb = grainyRecCb;
						l4In.receivedCr = grainyRecCr;
						l4In.cleanCb = grainyCleanCb;
						l4In.cleanCr = grainyCleanCr;
						l4In.hasCleanSplit = true;
						l4In.prevPeak = { &smoothPrevCb, &smoothPrevCr, &zeroMf, false };
						l4In.nextPeak = { &smoothNextCb, &smoothNextCr, &zeroMf, false };
						l4In.hasStepPrior = true;
						l4In.estimatedStepDelta = 24.0;
						l4In.retainedGrainVarCb.assign(static_cast<size_t>(cw * ch), 32.0);
						l4In.retainedGrainVarCr.assign(static_cast<size_t>(cw * ch), 32.0);

						TdV2ChromaEngine cpuL4(l4Cfg);
						sharedChromaGuard.engine.SetConfig(l4Cfg);
						sharedChromaGuard.engine.Reset();
						const ChromaProcessResult cL4Res = cpuL4.ProcessFrame(l4In, nullptr);
						const ChromaGpuProcessResult gL4Res =
							sharedChromaGuard.engine.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, l4In, nullptr, nullptr);
						Assert::IsTrue(gL4Res.succeeded);
						Assert::IsTrue(cL4Res.guardViolationCells >= 1u && gL4Res.guardViolationCells >= 1u,
							L"HIGH-T1: Multi-subtile Chroma (!canCacheSingle) must actively trigger Layer-4 guard add-back");
						Assert::AreEqual(cL4Res.guardViolationCells, gL4Res.guardViolationCells,
							L"HIGH-T1: Multi-subtile Chroma guardViolationCells CPU vs GPU parity mismatch");
						Assert::IsTrue(MaxAbsDiffFull(gL4Res.outputCb, cL4Res.outputCb) <= kChromaParityTol &&
						               MaxAbsDiffFull(gL4Res.outputCr, cL4Res.outputCr) <= kChromaParityTol,
							L"HIGH-T1: Multi-subtile Chroma !TD_CH_STORE_FINE_DIFF CPU vs GPU parity > 2e-3");
					}
				}
			}

			// =====================================================================
			// Part C: Adversarial Single-Texel NaN Dirty-Tile Guard on Multi-Ref K = 2
			//   - Luma `td_sh_any_bad`: single NaN in ref_clean (k=0 and k=1)
			//   - Chroma `td_ch_any_bad`: single NaN in ref_clean (.x Cb and .y Cr)
			//   - Chroma `cur_uv` + `!flagsClear`: single NaN in cur_uv on K=2,
			//     proving bit-512 bad-flag survives `k = 0 -> 1` and closes cell (0,0)
			//     while all clean tiles match CPU reference with zero NaN/Inf!
			// =====================================================================
			const double kNaN = std::numeric_limits<double>::quiet_NaN();

			// ---- C1: Luma K = 2 single-texel NaN in ref_clean (prevPeak k=0, and separately nextPeak k=1) ----
			{
				const int lw = 224, lh = 224, lcw = 14, lch = 14;
				const ActiveRect lFull = ActiveRect::Full(lw, lh);
				const ActiveRect dirtyTileLuma{ 0, 0, 16, 16 };
				const ActiveRect cleanTilesLuma{ 128, 128, lw, lh };
				const double dx = 0.5, dy = -0.25; // Sub-pixel bicubic warp exercises 4x4 footprint in td_sh_w[24][25]
				const CellMotionField prevMf = CellMotionField::Uniform(lcw, lch, -dx, -dy, -dx, -dy, RegionMotionClass::Camera);
				const CellMotionField nextMf = CellMotionField::Uniform(lcw, lch, +dx, +dy, +dx, +dy, RegionMotionClass::Camera);

				const TdV2Plane mCur  = RenderScene(lw, lh, 1.0 * dx, 1.0 * dy);
				const TdV2Plane mPrev = RenderScene(lw, lh, 0.0, 0.0);
				const TdV2Plane mNext = RenderScene(lw, lh, 2.0 * dx, 2.0 * dy);
				TdV2Plane curL = AddCodingDamage(mCur, 8.0, 23001u, 0.25, lFull);

				OwnedTex tRec(ctx.gpu), tPrev(ctx.gpu), tNext(ctx.gpu), tOutY(ctx.gpu), tOutClean(ctx.gpu), tOutDelta(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRec.tex, lw, lh, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tPrev.tex, lw, lh, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tNext.tex, lw, lh, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutY.tex, lw, lh, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutClean.tex, lw, lh, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutDelta.tex, lw, lh, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRec.tex, curL));

				Config cfg = MakePreset(Preset::Reference, Mode::On);
				cfg.enableLongAnchor = false;
				cfg.enableCarryForward = false;
				cfg.enableA2eEmpiricalPrior = false;

				// Test both interior (4, 4) (`ldsBicubicOk`) and active-border (0, 0) (`ldsClean` border bilinear, LOW-T2)!
				for (int nanCoord : { 4, 0 })
				{
					for (int nanRefSlot : { 0, 1 })
					{
						TdV2Plane prevRef = mPrev;
						TdV2Plane nextRef = mNext;
						if (nanRefSlot == 0)
							prevRef.at(nanCoord, nanCoord) = kNaN;
						else
							nextRef.at(nanCoord, nanCoord) = kNaN;

						Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tPrev.tex, prevRef));
						Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tNext.tex, nextRef));

						FrameProcessInput cpuIn{};
						cpuIn.seq = static_cast<uint64_t>(2310 + nanCoord * 4 + nanRefSlot);
						cpuIn.receivedY = curL;
						cpuIn.cleanY = curL;
						cpuIn.hasCleanSplit = true;
						cpuIn.activeRect = lFull;
						cpuIn.prevPeak = { &prevRef, &prevMf, false };
						cpuIn.nextPeak = { &nextRef, &nextMf, false };
						cpuIn.hasStepPrior = true;
						cpuIn.estimatedStepDelta = 28.0;

						TdV2ReferenceEngine cpuEng(cfg);
						const FrameProcessResult cpuRes = cpuEng.ProcessFrame(cpuIn, nullptr);

						GpuEngineGuard gpuGuard(ctx.gpu, cfg);
						GpuFrameInput gIn{};
						gIn.seq = cpuIn.seq;
						gIn.w = lw;
						gIn.h = lh;
						gIn.receivedYTex = tRec.tex;
						gIn.cleanYTex = tRec.tex;
						gIn.hasCleanSplit = true;
						gIn.activeRect = lFull;
						gIn.prevPeak = { tPrev.tex, &prevMf, false };
						gIn.nextPeak = { tNext.tex, &nextMf, false };
						gIn.hasStepPrior = true;
						gIn.estimatedStepDelta = 28.0;

						GpuFrameOutput gOut{};
						gOut.outputYTex = tOutY.tex;
						gOut.outputCleanTex = tOutClean.tex;
						gOut.tdDeltaTex = tOutDelta.tex;
						gOut.readbackCellDiagnostics = true;
						StandInRegistry gSi;

						Assert::IsTrue(gpuGuard.engine.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gIn, gOut, nullptr, &gSi),
							L"Luma K=2 ref_clean single-NaN ProcessFrameGpu failed");
						Assert::IsTrue(gOut.succeeded && gOut.dispatchCount > 0 && gOut.activeRefCount == 2u);
						Assert::IsTrue(gOut.borderBilinearPixels > 0u,
							L"LOW-T2: sub-pixel pan must exercise active-border bilinear branch");
						Assert::IsTrue(gOut.nonFiniteCells >= 1u && gSi.IsActive(StandInKind::NonFiniteClosure),
							L"Luma ref_clean single-NaN must report nonFiniteCells >= 1 and NonFiniteClosure");
						Assert::AreEqual(cpuRes.nonFiniteCells, gOut.nonFiniteCells,
							L"Luma ref_clean single-NaN nonFiniteCells CPU vs GPU parity mismatch");

						TdV2Plane gOutY, gOutClean, gDelta;
						bool anyBnd = false;
						Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOutY.tex, lw, lh, gOutY));
						Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOutClean.tex, lw, lh, gOutClean));
						Assert::IsTrue(Detail::DownloadDeltaRG32F(ctx.gpu, tOutDelta.tex, lw, lh, gDelta, anyBnd));
						AssertAllFinitePlane(gOutY, L"Luma ref_clean single-NaN outputY contains NaN/Inf");
						AssertAllFinitePlane(gOutClean, L"Luma ref_clean single-NaN outputClean contains NaN/Inf");
						AssertAllFinitePlane(gDelta, L"Luma ref_clean single-NaN tdDelta contains NaN/Inf");
						AssertAllFiniteTdMaps(gOut.tdMaps, L"Luma ref_clean single-NaN tdMaps contains NaN/Inf");

						// Dirty cell (0, 0) falls back safely to exact 0.0 delta, while clean tiles match CPU <= 1e-3!
						Assert::AreEqual(0.0, MaxAbsPlane(gDelta, dirtyTileLuma),
							L"Dirty Luma tile (0,0) must close to exact 0.0 tdDelta");
						TdV2Plane curLF32 = curL;
						for (double& v : curLF32.v)
							v = static_cast<double>(static_cast<float>(v));
						Assert::AreEqual(0.0, MaxAbsDiffRect(gOutY, curLF32, dirtyTileLuma),
							L"Dirty Luma tile (0,0) outputY must match R32F-uploaded receivedY bit-for-bit");
						Assert::IsTrue(MaxAbsDiffFull(gOutY, cpuRes.outputY) <= kGpuCpuParityTol,
							L"Luma K=2 ref_clean single-NaN full-frame parity vs CPU reference > 1e-3");
						Assert::IsTrue(MaxAbsDiffRect(gOutY, curL, cleanTilesLuma) > 1.5,
							L"Clean Luma tiles must still receive genuine non-zero temporal repair");
					}
				}
			}

			// ---- C2 & C3: Chroma K = 2 single-texel NaN in ref_clean (.x Cb / .y Cr) AND in cur_uv (+ !flagsClear bit-512) ----
			{
				const int lw = 320, lh = 320, cellPx = 16, lcw = lw / cellPx, lch = lh / cellPx; // 20x20 cells
				const int cW = lw / 2, cH = lh / 2;                                              // 160x160 coded (10x10 warp tiles)
				const ActiveRect lFull = ActiveRect::Full(lw, lh);
				const ActiveRect dirtyCodedCell{ 0, 0, 8, 8 };         // Coded cell (0, 0) containing injected NaN at (2, 2)
				const ActiveRect cleanCodedTiles{ 96, 96, cW, cH };    // Far outside blur + 5x5 cell-pooling support of (2, 2)
				const SitingSpec siting = SitingSpec::Left();
				const double panX = 1.0, panY = -0.5;
				const CellMotionField prevMf = CellMotionField::Uniform(lcw, lch, -panX, -panY, -panX, -panY, RegionMotionClass::Camera);
				const CellMotionField nextMf = CellMotionField::Uniform(lcw, lch, +panX, +panY, +panX, +panY, RegionMotionClass::Camera);

				auto sampleCb = [](double lx, double ly) -> double
				{
					return 512.0 + 42.0 * std::sin(2.0 * kPi * lx / 40.0) + 14.0 * std::cos(2.0 * kPi * ly / 12.0);
				};
				auto sampleCr = [](double lx, double ly) -> double
				{
					return 512.0 - 38.0 * std::cos(2.0 * kPi * ly / 36.0) + 13.0 * std::sin(2.0 * kPi * lx / 11.0);
				};

				TdV2Plane finCurCb(cW, cH, 0.0), finCurCr(cW, cH, 0.0);
				TdV2Plane finPrevCb(cW, cH, 0.0), finPrevCr(cW, cH, 0.0);
				TdV2Plane finNextCb(cW, cH, 0.0), finNextCr(cW, cH, 0.0);
				for (int cy = 0; cy < cH; ++cy)
				{
					const double ly = siting.CodedToLumaY(static_cast<double>(cy), 2);
					for (int cx = 0; cx < cW; ++cx)
					{
						const double lx = siting.CodedToLumaX(static_cast<double>(cx), 2);
						const double mCb = sampleCb(lx - panX, ly - panY);
						const double mCr = sampleCr(lx - panX, ly - panY);
						finPrevCb.at(cx, cy) = sampleCb(lx, ly);
						finPrevCr.at(cx, cy) = sampleCr(lx, ly);
						finNextCb.at(cx, cy) = sampleCb(lx - 2.0 * panX, ly - 2.0 * panY);
						finNextCr.at(cx, cy) = sampleCr(lx - 2.0 * panX, ly - 2.0 * panY);
						// Strong non-zero error across EVERY cell including finite neighbor (5, 5) inside cell (0, 0)!
						finCurCb.at(cx, cy) = mCb + 6.0 * std::cos(2.0 * kPi * (cx + cy) / 9.0);
						finCurCr.at(cx, cy) = mCr - 5.5 * std::sin(2.0 * kPi * (cx - cy + 2) / 9.0);
					}
				}
				// P-TD C3 item 1 (ptd-spec.md): two coded tiles known by construction, far from the NaN cell (0, 0) and outside
				// the 5x5-cell pooling support (16 coded px) of cleanCodedTiles (x >= 96):
				//   flat tile   coded [8, 40) x [96, 128): constant picture, cur carries a SMOOTH (period 32 coded px) error;
				//   detail tile coded [40, 80) x [88, 136): pure 2D fine-band (H-band) detail (luma period 4x4 px = coded Nyquist
				//     2x2 px, <= 1e-3 M-band leakage and zero L-band leakage; >= 10 coded px margin > L-band blur radius 8 px)
				//     moving with the pan, cur exact (no error).
				const ActiveRect flatTileFull{ 8, 96, 40, 128 };
				const ActiveRect detailTileFull{ 40, 88, 80, 136 };
				for (int cy = flatTileFull.y0; cy < flatTileFull.y1; ++cy)
				{
					for (int cx = flatTileFull.x0; cx < flatTileFull.x1; ++cx)
					{
						finPrevCb.at(cx, cy) = 500.0;
						finPrevCr.at(cx, cy) = 530.0;
						finNextCb.at(cx, cy) = 500.0;
						finNextCr.at(cx, cy) = 530.0;
						finCurCb.at(cx, cy) = 500.0 + 6.0 * std::cos(2.0 * kPi * cx / 32.0);
						finCurCr.at(cx, cy) = 530.0 - 5.5 * std::sin(2.0 * kPi * cy / 32.0);
					}
				}
				for (int cy = detailTileFull.y0; cy < detailTileFull.y1; ++cy)
				{
					const double ly = siting.CodedToLumaY(static_cast<double>(cy), 2);
					for (int cx = detailTileFull.x0; cx < detailTileFull.x1; ++cx)
					{
						const double lx = siting.CodedToLumaX(static_cast<double>(cx), 2);
						auto detailCb = [](double x, double y) {
							return 512.0 + 10.0 * std::sin(2.0 * kPi * x / 4.0 + 0.785) * std::cos(2.0 * kPi * y / 4.0 + 0.785);
						};
						auto detailCr = [](double x, double y) {
							return 512.0 + 10.0 * std::sin(2.0 * kPi * x / 4.0 + 0.95) * std::cos(2.0 * kPi * y / 4.0 + 0.62);
						};
						finPrevCb.at(cx, cy) = detailCb(lx, ly);
						finPrevCr.at(cx, cy) = detailCr(lx, ly);
						finNextCb.at(cx, cy) = detailCb(lx - 2.0 * panX, ly - 2.0 * panY);
						finNextCr.at(cx, cy) = detailCr(lx - 2.0 * panX, ly - 2.0 * panY);
						finCurCb.at(cx, cy) = detailCb(lx - panX, ly - panY);
						finCurCr.at(cx, cy) = detailCr(lx - panX, ly - panY);
					}
				}

				Config chCfg = MakePreset(Preset::Reference, Mode::On);
				chCfg.enableLongAnchor = false;
				chCfg.enableCarryForward = false;
				chCfg.enableA2eEmpiricalPrior = false;

				// Finite CPU reference baseline on the clean 320x320 scene (and verify cell (0, 0) is actively repaired when finite!).
				ChromaProcessInput cpuFinIn{};
				cpuFinIn.seq = 2400u;
				cpuFinIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
				cpuFinIn.codedSubsampling = ChromaSubsampling::Yuv420;
				cpuFinIn.siting = siting;
				cpuFinIn.lumaW = lw;
				cpuFinIn.lumaH = lh;
				cpuFinIn.activeRect = lFull;
				cpuFinIn.receivedCb = finCurCb;
				cpuFinIn.receivedCr = finCurCr;
				cpuFinIn.cleanCb = finCurCb;
				cpuFinIn.cleanCr = finCurCr;
				cpuFinIn.hasCleanSplit = true;
				cpuFinIn.prevPeak = { &finPrevCb, &finPrevCr, &prevMf, false };
				cpuFinIn.nextPeak = { &finNextCb, &finNextCr, &nextMf, false };
				cpuFinIn.hasStepPrior = true;
				cpuFinIn.estimatedStepDelta = 28.0;

				TdV2ChromaEngine cpuFinEng(chCfg);
				const ChromaProcessResult cpuFinRes = cpuFinEng.ProcessFrame(cpuFinIn, nullptr);
				ChromaProcessInput cpuFinNoSplitIn = cpuFinIn;
				cpuFinNoSplitIn.seq = 2401u;
				cpuFinNoSplitIn.hasCleanSplit = false;
				TdV2ChromaEngine cpuFinNoSplitEng(chCfg);
				const ChromaProcessResult cpuFinNoSplitRes = cpuFinNoSplitEng.ProcessFrame(cpuFinNoSplitIn, nullptr);
				Assert::IsTrue(MaxAbsPlane(cpuFinRes.codedDeltaCb, dirtyCodedCell) > 1.5 &&
				               MaxAbsPlane(cpuFinRes.codedDeltaCr, dirtyCodedCell) > 1.5,
					L"Non-vacuity: finite cell (0, 0) must produce > 1.5 code chroma delta when unpoisoned");
				Assert::IsTrue(MaxAbsPlane(cpuFinRes.codedDeltaCb, cleanCodedTiles) > 1.5 &&
				               MaxAbsPlane(cpuFinRes.codedDeltaCr, cleanCodedTiles) > 1.5,
					L"Non-vacuity: distant clean chroma tiles must produce > 1.5 code delta");

				OwnedTex tRecUv(ctx.gpu), tCleanUv(ctx.gpu), tPrevUv(ctx.gpu), tNextUv(ctx.gpu);
				OwnedTex tOutCodedDelta(ctx.gpu), tOutDelivUv(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRecUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tCleanUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tPrevUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tNextUv.tex, cW, cH, fmtRG32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutCodedDelta.tex, cW, cH, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutDelivUv.tex, cW, cH, fmtRGBA32, true, true, false, true));

				// (C2) Single NaN texel in ref_clean on K = 2 (slot 0 prevPeak .x Cb, and slot 1 nextPeak .y Cr)
				for (int nanRefCase : { 0, 1 })
				{
					TdV2Plane pCb = finPrevCb, pCr = finPrevCr;
					TdV2Plane nCb = finNextCb, nCr = finNextCr;
					if (nanRefCase == 0)
						pCb.at(2, 2) = kNaN; // .x lane of RG32F prevPeak
					else
						nCr.at(2, 2) = kNaN; // .y lane of RG32F nextPeak

					Assert::IsTrue(uploadPackedUvRG32F(tRecUv.tex, finCurCb, finCurCr));
					Assert::IsTrue(uploadPackedUvRG32F(tCleanUv.tex, finCurCb, finCurCr));
					Assert::IsTrue(uploadPackedUvRG32F(tPrevUv.tex, pCb, pCr));
					Assert::IsTrue(uploadPackedUvRG32F(tNextUv.tex, nCb, nCr));

					ChromaProcessInput cpuNanRefIn = cpuFinIn;
					cpuNanRefIn.seq = static_cast<uint64_t>(2410 + nanRefCase);
					cpuNanRefIn.prevPeak = { &pCb, &pCr, &prevMf, false };
					cpuNanRefIn.nextPeak = { &nCb, &nCr, &nextMf, false };
					TdV2ChromaEngine cpuNanRefEng(chCfg);
					const ChromaProcessResult cpuNanRefRes = cpuNanRefEng.ProcessFrame(cpuNanRefIn, nullptr);

					ChromaEngineGuard chGuard(ctx.gpu, chCfg);
					ChromaGpuInput gIn{};
					gIn.seq = cpuNanRefIn.seq;
					gIn.lumaW = lw;
					gIn.lumaH = lh;
					gIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
					gIn.codedSubsampling = ChromaSubsampling::Yuv420;
					gIn.siting = siting;
					gIn.activeRect = lFull;
					gIn.receivedTex = tRecUv.tex;
					gIn.cleanUvTex = tCleanUv.tex;
					gIn.hasCleanSplit = true;
					gIn.prevPeak = { tPrevUv.tex, &prevMf, false };
					gIn.nextPeak = { tNextUv.tex, &nextMf, false };
					gIn.hasStepPrior = true;
					gIn.estimatedStepDelta = 28.0;

					ChromaGpuOutput gOut{};
					gOut.outCodedDeltaTex = tOutCodedDelta.tex;
					gOut.outDeliveredUvTex = tOutDelivUv.tex;
					gOut.readbackCellDiagnostics = true;
					StandInRegistry gSi;

					Assert::IsTrue(chGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gIn, gOut, nullptr, &gSi),
						L"Chroma K=2 ref_clean single-NaN ProcessChromaGpu failed");
					Assert::IsTrue(gOut.succeeded && gOut.dispatchCount > 0 && gOut.activeRefCount == 2u);
					Assert::IsTrue(gOut.nonFiniteCells >= 1u && gSi.IsActive(StandInKind::NonFiniteClosure));

					TdV2Plane gDeltaCb, gDeltaCr, gOutCb, gOutCr;
					Assert::IsTrue(downloadPackedUvRG32F(tOutCodedDelta.tex, cW, cH, gDeltaCb, gDeltaCr));
					Assert::IsTrue(downloadDeliveredUvRGBA32F(tOutDelivUv.tex, cW, cH, gOutCb, gOutCr));
					AssertAllFinitePlane(gDeltaCb, L"Chroma ref_clean NaN codedDeltaCb non-finite");
					AssertAllFinitePlane(gDeltaCr, L"Chroma ref_clean NaN codedDeltaCr non-finite");
					AssertAllFinitePlane(gOutCb, L"Chroma ref_clean NaN outCb non-finite");
					AssertAllFinitePlane(gOutCr, L"Chroma ref_clean NaN outCr non-finite");

					Assert::AreEqual(0.0, MaxAbsPlane(gDeltaCb, dirtyCodedCell), L"Chroma ref_clean NaN dirty cell codedDeltaCb != 0");
					Assert::AreEqual(0.0, MaxAbsPlane(gDeltaCr, dirtyCodedCell), L"Chroma ref_clean NaN dirty cell codedDeltaCr != 0");
					Assert::IsTrue(MaxAbsDiffRect(gOutCb, cpuNanRefRes.outputCb, cleanCodedTiles) <= 2e-3 &&
					               MaxAbsDiffRect(gOutCr, cpuNanRefRes.outputCr, cleanCodedTiles) <= 2e-3,
						L"Chroma ref_clean NaN clean tiles must match CPU reference <= 2e-3");
					Assert::IsTrue(MaxAbsDiffRect(gOutCb, finCurCb, cleanCodedTiles) > 1.5 &&
					               MaxAbsDiffRect(gOutCr, finCurCr, cleanCodedTiles) > 1.5,
						L"Chroma ref_clean NaN clean tiles must retain genuine temporal repair");
				}

				// (C3) Single NaN texel in cur_uv on multi-ref K = 2 (both standard C2A/C2B path AND lean luma-reuse C2_lean_diag path!):
				//      On ref pass 1 (`flagsClear == true`), `c1_warp` fetches `cur_uv(2, 2)` and sets bit-512 in `refFlags[0]`.
				//      On ref pass 2 (`!flagsClear`), `c1_warp` skips `cur_uv` fetch and MUST preserve `(prevFlags & 512u)`!
				//      If `!flagsClear` dropped bit-512, finite pixels like (5, 5) in dirty cell (0, 0) would NOT close to 0.0!
				Assert::IsTrue(uploadPackedUvRG32F(tPrevUv.tex, finPrevCb, finPrevCr));
				Assert::IsTrue(uploadPackedUvRG32F(tNextUv.tex, finNextCb, finNextCr));

				// Prepare valid Luma K = 2 weights/diags/motionGate on 320x320 so we can also test lean reuse on cur_uv NaN!
				const TdV2Plane mLumaCur = AddCodingDamage(RenderScene(lw, lh, panX, panY), 9.0, 2450u, 0.25, lFull);
				const TdV2Plane mLumaPrev = RenderScene(lw, lh, 0.0, 0.0);
				const TdV2Plane mLumaNext = RenderScene(lw, lh, 2.0 * panX, 2.0 * panY);
				Config luma320Cfg = chCfg;
				luma320Cfg.chromaReuseLumaWeights = true;
				luma320Cfg.enableLeanChromaLumaReuse = true;
				GpuEngineGuard luma320Guard(ctx.gpu, luma320Cfg);
				{
					FrameProcessInput l320In{};
					l320In.seq = 2450u;
					l320In.receivedY = mLumaCur;
					l320In.cleanY = mLumaCur;
					l320In.hasCleanSplit = true;
					l320In.activeRect = lFull;
					l320In.prevPeak = { &mLumaPrev, &prevMf, false };
					l320In.nextPeak = { &mLumaNext, &nextMf, false };
					l320In.hasStepPrior = true;
					l320In.estimatedStepDelta = 28.0;
					const GpuProcessResult l320Res = luma320Guard.engine.ProcessFrame(ctx.gpu, ctx.dispatch, l320In, nullptr, nullptr);
					Assert::IsTrue(l320Res.succeeded && l320Res.activeRefCount == 2u);
				}

				for (int curNanMode : { 0, 1, 2 })
				{
					// Mode 0: hasCleanSplit=true, cleanUvTex.Cb(2,2)=NaN, standard C2A/C2B path
					// Mode 1: hasCleanSplit=true, cleanUvTex.Cr(2,2)=NaN, lean luma-reuse path (tests c2_lean_diag bit-512!)
					// Mode 2: hasCleanSplit=false, receivedTex.Cb(2,2)=NaN, standard C2A/C2B + c0_apply NaN closure
					TdV2Plane recCb = finCurCb, recCr = finCurCr;
					TdV2Plane clnCb = finCurCb, clnCr = finCurCr;
					if (curNanMode == 0)
						clnCb.at(2, 2) = kNaN;
					else if (curNanMode == 1)
						clnCr.at(2, 2) = kNaN;
					else
						recCb.at(2, 2) = kNaN;

					Assert::IsTrue(uploadPackedUvRG32F(tRecUv.tex, recCb, recCr));
					Assert::IsTrue(uploadPackedUvRG32F(tCleanUv.tex, clnCb, clnCr));

					Config modeCfg = chCfg;
					if (curNanMode == 1)
					{
						modeCfg.chromaReuseLumaWeights = true;
						modeCfg.enableLeanChromaLumaReuse = true;
					}
					ChromaEngineGuard chCurNanGuard(ctx.gpu, modeCfg);

					RefRole roles320[3] = {
						static_cast<RefRole>(luma320Guard.engine.LastLumaRefRole(0)),
						static_cast<RefRole>(luma320Guard.engine.LastLumaRefRole(1)),
						static_cast<RefRole>(luma320Guard.engine.LastLumaRefRole(2))
					};

					ChromaGpuInput gIn{};
					gIn.seq = static_cast<uint64_t>(2460 + curNanMode);
					gIn.lumaW = lw;
					gIn.lumaH = lh;
					gIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
					gIn.codedSubsampling = ChromaSubsampling::Yuv420;
					gIn.siting = siting;
					gIn.activeRect = lFull;
					gIn.receivedTex = tRecUv.tex;
					gIn.cleanUvTex = (curNanMode == 2) ? nullptr : tCleanUv.tex;
					gIn.hasCleanSplit = (curNanMode != 2);
					gIn.prevPeak = { tPrevUv.tex, &prevMf, false };
					gIn.nextPeak = { tNextUv.tex, &nextMf, false };
					gIn.hasStepPrior = true;
					gIn.estimatedStepDelta = 28.0;
					if (curNanMode == 1)
					{
						gIn.lumaCellWeightsTex = luma320Guard.engine.LastLumaCellWeightsTex();
						gIn.lumaCellDiagCTex = luma320Guard.engine.LastLumaCellDiagCTex();
						gIn.lumaMotionGateTex = luma320Guard.engine.LastLumaMotionGateTex();
						gIn.lumaRefRoles = roles320;
						gIn.lumaActiveRefCount = luma320Guard.engine.LastLumaActiveRefCount();
					}

					ChromaGpuOutput gOut{};
					gOut.outCodedDeltaTex = tOutCodedDelta.tex;
					gOut.outDeliveredUvTex = tOutDelivUv.tex;
					gOut.readbackCellDiagnostics = true;
					StandInRegistry gSi;

					Assert::IsTrue(chCurNanGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gIn, gOut, nullptr, &gSi),
						L"Chroma K=2 cur_uv single-NaN ProcessChromaGpu failed");
					Assert::IsTrue(gOut.succeeded && gOut.dispatchCount > 0 && gOut.activeRefCount == 2u,
						L"Chroma K=2 cur_uv single-NaN must execute multi-ref GPU dispatches (activeRefCount == 2)");
					if (curNanMode == 1)
						Assert::IsTrue(gOut.usedLeanLumaReuse, L"Mode 1 must exercise lean luma reuse");

					// Bit-512 preservation across k = 0 -> 1 (`!flagsClear`):
					Assert::IsTrue(gOut.nonFiniteCells >= 1u && gSi.IsActive(StandInKind::NonFiniteClosure),
						L"Chroma K=2 cur_uv NaN must preserve bit-512 across !flagsClear and report nonFiniteCells >= 1");

					TdV2Plane gDeltaCb, gDeltaCr, gOutCb, gOutCr;
					Assert::IsTrue(downloadPackedUvRG32F(tOutCodedDelta.tex, cW, cH, gDeltaCb, gDeltaCr));
					Assert::IsTrue(downloadDeliveredUvRGBA32F(tOutDelivUv.tex, cW, cH, gOutCb, gOutCr));
					AssertAllFinitePlane(gDeltaCb, L"Chroma cur_uv NaN codedDeltaCb contains NaN/Inf");
					AssertAllFinitePlane(gDeltaCr, L"Chroma cur_uv NaN codedDeltaCr contains NaN/Inf");
					AssertAllFinitePlane(gOutCb, L"Chroma cur_uv NaN outCb contains NaN/Inf");
					AssertAllFinitePlane(gOutCr, L"Chroma cur_uv NaN outCr contains NaN/Inf");

					// Entire dirty cell (0, 0) (including finite pixel (5, 5)!) MUST hard-close to exact 0.0 delta!
					Assert::AreEqual(0.0, MaxAbsPlane(gDeltaCb, dirtyCodedCell),
						L"Bit-512 !flagsClear guard: dirty cell (0, 0) codedDeltaCb must close to exact 0.0 across K=2");
					Assert::AreEqual(0.0, MaxAbsPlane(gDeltaCr, dirtyCodedCell),
						L"Bit-512 !flagsClear guard: dirty cell (0, 0) codedDeltaCr must close to exact 0.0 across K=2");

					// Clean tiles match CPU reference on modes 0 (hasCleanSplit=true) & 2 (hasCleanSplit=false) (<= 2e-3)!
					if (curNanMode != 1)
					{
						const ChromaProcessResult& refFin = (curNanMode == 2) ? cpuFinNoSplitRes : cpuFinRes;
						Assert::IsTrue(MaxAbsDiffRect(gOutCb, refFin.outputCb, cleanCodedTiles) <= 2e-3 &&
						               MaxAbsDiffRect(gOutCr, refFin.outputCr, cleanCodedTiles) <= 2e-3,
							L"Chroma K=2 cur_uv NaN clean tiles must match finite CPU reference <= 2e-3");
					}
					if (curNanMode != 2)
					{
						Assert::IsTrue(MaxAbsDiffRect(gOutCb, finCurCb, cleanCodedTiles) > 1.5 &&
						               MaxAbsDiffRect(gOutCr, finCurCr, cleanCodedTiles) > 1.5,
							L"Chroma K=2 cur_uv NaN clean tiles must retain genuine temporal repair > 1.5 codes");
					}
					else
					{
						// Mode 2 (hasCleanSplit=false): P-TD C3 item 1 - the former third disjunct (CPU does not repair) made this
						// assert unfailable; it is removed. Instead, on tiles known by construction (interiors, 4 coded px margin):
						//   flat tile: the smooth injected error (amplitudes known analytically) must be repaired by BOTH GPU and CPU
						//     by more than its measurement floor: the 3-sigma sampling error of an RMS estimate over the N interior
						//     coded pixels, 3 * rms(err) / sqrt(2 N) (chi-square), so a "repair" is never noise.
						//   detail tile (no error, exact refs): fine detail protected, |out - cur| <= the chroma parity bound (2e-3),
						//     and GPU == CPU within the same bound.
						const ActiveRect flatTile{ 12, 100, 36, 124 };
						const ActiveRect detailTile{ 50, 98, 70, 126 };
						constexpr double kTileParity = 2e-3;   // existing chroma parity bound (cleanCodedTiles above)
						const double nFlat = static_cast<double>(flatTile.Width() * flatTile.Height());
						auto rmsErr = [&](const TdV2Plane& out, bool cr) -> double
						{
							double s = 0.0;
							size_t n = 0;
							for (int y = flatTile.y0; y < flatTile.y1; ++y)
							{
								for (int x = flatTile.x0; x < flatTile.x1; ++x)
								{
									const double master = cr ? 530.0 : 500.0;
									s += (out.at(x, y) - master) * (out.at(x, y) - master);
									++n;
								}
							}
							return std::sqrt(s / static_cast<double>(n));
						};
						const double errCb = rmsErr(finCurCb, false);
						const double errCr = rmsErr(finCurCr, true);
						const double floorCb = 3.0 * errCb / std::sqrt(2.0 * nFlat);
						const double floorCr = 3.0 * errCr / std::sqrt(2.0 * nFlat);
						// Negative control (Rule 3): an un-repaired output (out == cur) must fail the floor.
						Assert::IsFalse(errCb - rmsErr(finCurCb, false) > floorCb, L"C3 negative control: no repair must fail the floor");
						const double gRemCb = errCb - rmsErr(gOutCb, false);
						const double gRemCr = errCr - rmsErr(gOutCr, true);
						const double cRemCb = errCb - rmsErr(cpuFinNoSplitRes.outputCb, false);
						const double cRemCr = errCr - rmsErr(cpuFinNoSplitRes.outputCr, true);
						Assert::IsTrue(gRemCb > floorCb && gRemCr > floorCr,
							FormatMsg("C3 Mode 2 flat tile: GPU removed Cb %.4f Cr %.4f <= floor %.4f / %.4f", gRemCb, gRemCr, floorCb, floorCr).c_str());
						Assert::IsTrue(cRemCb > floorCb && cRemCr > floorCr,
							FormatMsg("C3 Mode 2 flat tile: CPU removed Cb %.4f Cr %.4f <= floor %.4f / %.4f", cRemCb, cRemCr, floorCb, floorCr).c_str());
						Assert::IsTrue(MaxAbsDiffRect(gOutCb, finCurCb, detailTile) <= kTileParity &&
						               MaxAbsDiffRect(gOutCr, finCurCr, detailTile) <= kTileParity,
							FormatMsg("C3 Mode 2 detail tile: GPU changed protected fine detail by Cb %.6f Cr %.6f",
								MaxAbsDiffRect(gOutCb, finCurCb, detailTile), MaxAbsDiffRect(gOutCr, finCurCr, detailTile)).c_str());
						Assert::IsTrue(MaxAbsDiffRect(gOutCb, cpuFinNoSplitRes.outputCb, detailTile) <= kTileParity &&
						               MaxAbsDiffRect(gOutCr, cpuFinNoSplitRes.outputCr, detailTile) <= kTileParity,
							L"C3 Mode 2 detail tile: GPU vs CPU no-split parity <= 2e-3");
					}
				}
			}
			ctx.AssertCleanLog("TdV2SpecializedShaderPermutationsAndDirtyTileNanParity");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Step5BLateCarryFastObjectSweptMaskProtectsCurrentAndWarpedCorridorOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Step5BLateCarryFastObjectSweptMaskProtectsCurrentAndWarpedCorridorOnGpu)
		{
			WarpGpuContext ctx;
			ctx.AssertReady();
			const int w = 128, h = 96, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx; // 8 x 6 cells
			const ActiveRect full{ 0, 0, w, h };

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtR8 = pl_find_fmt(ctx.gpu, PL_FMT_UNORM, 1, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmtR32);
			Assert::IsNotNull(fmtR8);

			struct OwnedTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit OwnedTex(pl_gpu g) : gpu(g) {}
				~OwnedTex() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};
			OwnedTex onTimeDelta(ctx.gpu), onTimeClean(ctx.gpu), lateClean(ctx.gpu), outMasked(ctx.gpu), outUnmasked(ctx.gpu), maskTex(ctx.gpu);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, onTimeDelta.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, onTimeClean.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, lateClean.tex, w, h, fmtR32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outMasked.tex, w, h, fmtR32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outUnmasked.tex, w, h, fmtR32, true, true, false, true));

			// Build a cw x ch (8x6) R8_UNORM fast-object swept corridor mask marking cell (4, 3) = 255.
			std::vector<uint8_t> r8Mask(static_cast<size_t>(cw * ch), 0u);
			r8Mask[3u * static_cast<size_t>(cw) + 4u] = 255u;
			{
				pl_tex_params mp{};
				mp.w = cw; mp.h = ch; mp.format = fmtR8;
				mp.sampleable = true; mp.initial_data = r8Mask.data();
				maskTex.tex = pl_tex_create(ctx.gpu, &mp);
				Assert::IsNotNull(maskTex.tex);
			}

			TdV2Plane master(w, h, 420.0);
			TdV2Plane initDelta(w, h, 6.0);
			TdV2Plane lateCur(w, h, 408.0); // master - lateCur = +12.0 > 0, aligned with +6.0 carry delta
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, onTimeDelta.tex, initDelta));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, onTimeClean.tex, master));
			Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, lateClean.tex, lateCur));

			// Uniform +16 px horizontal motion so cell (3, 3) backward-samples cell (4, 3) (cl.x = ax0 + 16).
			const CellMotionField panMf = CellMotionField::Uniform(
				cw, ch, 16.0, 0.0, 16.0, 0.0, RegionMotionClass::Camera);

			struct LateCarryGuard
			{
				pl_gpu gpu = nullptr;
				TdV2GpuLateCarryController ctrl;
				explicit LateCarryGuard(pl_gpu g) : gpu(g) {}
				~LateCarryGuard() { ctrl.Reset(gpu); }
				LateCarryGuard(const LateCarryGuard&) = delete;
				LateCarryGuard& operator=(const LateCarryGuard&) = delete;
			};

			// 1) Positive control: shared R8_UNORM fastObjectMaskTex zeroes carry at BOTH current cell (4,3) AND warped cell (3,3)!
			LateCarryGuard lcMasked(ctx.gpu);
			StandInRegistry standInsMasked;
			Assert::IsTrue(lcMasked.ctrl.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 50u, onTimeDelta.tex, onTimeClean.tex, &standInsMasked));
			GpuLateCarryInput inMasked{};
			inMasked.seq = 51u;
			inMasked.curCleanTex = lateClean.tex;
			inMasked.active = full;
			inMasked.cpuMotion = &panMf;
			inMasked.fastObjectMaskTex = maskTex.tex;
			inMasked.stepTotalVar = 64.0;
			inMasked.pixelBoundKappa = 2.0;
			inMasked.cellPx = cellPx;
			const GpuLateCarryDecision decMasked = lcMasked.ctrl.OnLateFrameGpu(ctx.gpu, ctx.dispatch, inMasked, outMasked.tex, &standInsMasked);
			Assert::IsTrue(decMasked.carried && !decMasked.expired);
			Assert::IsTrue(standInsMasked.IsActive(StandInKind::FastObjectMaskActive),
				L"H4 LateCarry with fastObjectMaskTex must engage StandInKind::FastObjectMaskActive");

			TdV2Plane deltaMasked;
			Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outMasked.tex, w, h, deltaMasked));
			Assert::AreEqual(0.0, deltaMasked.at(4 * 16 + 8, 3 * 16 + 8), 1e-6,
				L"Current fast-object masked cell (4, 3) must output exact 0.0 H4 carry delta");
			Assert::AreEqual(0.0, deltaMasked.at(3 * 16 + 8, 3 * 16 + 8), 1e-6,
				L"Warped source cell landing inside fast-object mask (3, 3 -> 4, 3) must output exact 0.0 H4 carry delta");
			Assert::IsTrue(deltaMasked.at(1 * 16 + 8, 1 * 16 + 8) > 3.5,
				L"Unmasked background cell (1, 1) must retain decayed +4.0 H4 carry delta");

			// 2) Mandatory same-input negative control (fastObjectMaskTex = nullptr): stale carry bleeds into both cells!
			LateCarryGuard lcUnmasked(ctx.gpu);
			Assert::IsTrue(lcUnmasked.ctrl.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 50u, onTimeDelta.tex, onTimeClean.tex));
			GpuLateCarryInput inUnmasked = inMasked;
			inUnmasked.fastObjectMaskTex = nullptr;
			const GpuLateCarryDecision decUnmasked = lcUnmasked.ctrl.OnLateFrameGpu(ctx.gpu, ctx.dispatch, inUnmasked, outUnmasked.tex);
			Assert::IsTrue(decUnmasked.carried && !decUnmasked.expired);
			TdV2Plane deltaUnmasked;
			Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, outUnmasked.tex, w, h, deltaUnmasked));
			Assert::IsTrue(deltaUnmasked.at(4 * 16 + 8, 3 * 16 + 8) > 3.5 && deltaUnmasked.at(3 * 16 + 8, 3 * 16 + 8) > 3.5,
				L"Negative control: without fastObjectMaskTex, H4 late-carry bleeds >3.5 codes across fast-object corridor");
			ctx.AssertCleanLog("Step5BLateCarryFastObjectSweptMaskProtectsCurrentAndWarpedCorridorOnGpu");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Phase2A_LateCarrySignedR16Quantization_CleanCodeScale_AndHighBitDepthParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase2A_LateCarrySignedR16Quantization_CleanCodeScale_AndHighBitDepthParity)
		{
			struct CheckedWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				static void LogCb(void* priv, enum pl_log_level level, const char* msg)
				{
					if (level > PL_LOG_WARN || !priv || !msg)
						return;
					const std::string s(msg);
					if (s.find("Spent ") != std::string::npos &&
					    s.find(" ms ") != std::string::npos &&
					    s.find("(slow!)") != std::string::npos)
						return;
					auto* out = static_cast<std::string*>(priv);
					if (!out->empty())
						out->push_back('\n');
					out->append(s);
				}

				CheckedWarpCtx()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_cb = &LogCb;
					lp.log_priv = &capturedLog;
					log = pl_log_create(PL_API_VER, &lp);
					if (log != nullptr)
					{
						const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
						d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
						if (d3d11 != nullptr)
						{
							gpu = d3d11->gpu;
							if (gpu != nullptr)
								dispatch = pl_dispatch_create(log, gpu);
						}
					}
				}

				~CheckedWarpCtx()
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
					Assert::IsNotNull(log, L"pl_log_create failed");
					Assert::IsNotNull(d3d11, L"pl_d3d11_create failed");
					Assert::IsNotNull(gpu, L"d3d11->gpu is null");
					Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
				}

				void AssertCleanLog() const
				{
					const std::wstring wmsg(capturedLog.begin(), capturedLog.end());
					Assert::IsTrue(capturedLog.empty(),
						(L"Unexpected libplacebo warning/error: " + wmsg).c_str());
				}
			};

			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit TexGuard(pl_gpu g) : gpu(g) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};

			struct LateCarryGuard
			{
				pl_gpu gpu = nullptr;
				TdV2GpuLateCarryController lc;
				explicit LateCarryGuard(pl_gpu g) : gpu(g) {}
				~LateCarryGuard() { lc.Reset(gpu); }
			};

			CheckedWarpCtx ctx;
			ctx.AssertReady();

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R16);
			Assert::IsNotNull(fmtR32);
			Assert::IsNotNull(fmtR16);

			const int w = 96, h = 64, cellPx = 16;
			const int cw = w / cellPx, ch = h / cellPx;
			const ActiveRect full = ActiveRect::Full(w, h);
			const ActiveRect interior{ 8, 8, w - 8, h - 8 };

			auto uploadR16Affine = [&](const TdV2Plane& pl, int bits, TexGuard& tg) {
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tg.tex, pl.w, pl.h, fmtR16, true, false, true, false));
				std::vector<uint16_t> u16(pl.v.size(), 0u);
				const double step = Native16BridgeStepU16(bits);
				for (size_t i = 0; i < pl.v.size(); ++i)
				{
					const double q = std::round(kNative16BridgeZeroU16 + pl.v[i] * step);
					u16[i] = static_cast<uint16_t>((std::max)(0.0, (std::min)(65535.0, q)));
				}
				pl_tex_transfer_params xp{};
				xp.tex = tg.tex;
				xp.ptr = u16.data();
				xp.row_pitch = static_cast<size_t>(pl.w) * sizeof(uint16_t);
				Assert::IsTrue(pl_tex_upload(ctx.gpu, &xp));
			};

			// 1. Positive and negative deltas across 2 hops (2/3, 1/3) with sub-pixel motion (vx=-1.25, vy=+0.75) vs CPU.
			{
				const double stripDeltas[6] = { -42.75, -3.125, -1.0 / 256.0, 0.0, +19.375, +96.5 };
				TdV2Plane srcDelta(w, h, 0.0), srcClean(w, h, 500.0), lateClean1(w, h, 500.0), lateClean2(w, h, 500.0);
				for (int y = 0; y < h; ++y)
				{
					const int band = (std::min)(5, y / 10);
					const double d = stripDeltas[band];
					for (int x = 0; x < w; ++x)
					{
						srcDelta.at(x, y) = d;
						srcClean.at(x, y) = 500.0;
						// Align desiredDir = srcClean - lateClean with the sign of d and magnitude > |d|.
						lateClean1.at(x, y) = 500.0 - 1.5 * d;
						lateClean2.at(x, y) = 500.0 - 1.5 * d;
					}
				}
				const CellMotionField subpelMv = CellMotionField::Uniform(cw, ch, -1.25, 0.75, -1.25, 0.75, RegionMotionClass::Camera);

				LateCarryContext kappa3Ctx{};
				kappa3Ctx.pixelBoundKappa = 3.0;
				TdV2LateCarryController cpuLc;
				cpuLc.OnOnTimeFrame(srcDelta, nullptr, &srcClean);
				const LateCarryDecision cpuHop1 = cpuLc.OnLateFrame(lateClean1, full, &subpelMv, 2500.0, cw, ch, cellPx, nullptr, &kappa3Ctx);
				const LateCarryDecision cpuHop2 = cpuLc.OnLateFrame(lateClean2, full, &subpelMv, 2500.0, cw, ch, cellPx, nullptr, &kappa3Ctx);
				Assert::IsTrue(cpuHop1.carried && cpuHop2.carried);

				TexGuard tDelta(ctx.gpu), tSrcClean(ctx.gpu), tLate1(ctx.gpu), tLate2(ctx.gpu), tOut1(ctx.gpu), tOut2(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tDelta.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tSrcClean.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tLate1.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tLate2.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOut1.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOut2.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tDelta.tex, srcDelta));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tSrcClean.tex, srcClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tLate1.tex, lateClean1));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tLate2.tex, lateClean2));

				LateCarryGuard gpuLc(ctx.gpu);
				Assert::IsTrue(gpuLc.lc.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 10u, tDelta.tex, tSrcClean.tex, nullptr, 1.0, 10));

				GpuLateCarryInput in1{};
				in1.seq = 11u; in1.curCleanTex = tLate1.tex; in1.active = full;
				in1.cpuMotion = &subpelMv; in1.stepTotalVar = 2500.0; in1.pixelBoundKappa = 3.0;
				in1.cellPx = cellPx; in1.curCleanCodeScale = 1.0; in1.sourceBits = 10;
				const GpuLateCarryDecision gHop1 = gpuLc.lc.OnLateFrameGpu(ctx.gpu, ctx.dispatch, in1, tOut1.tex);
				Assert::IsTrue(gHop1.carried && !gHop1.expired);

				GpuLateCarryInput in2 = in1;
				in2.seq = 12u; in2.curCleanTex = tLate2.tex;
				const GpuLateCarryDecision gHop2 = gpuLc.lc.OnLateFrameGpu(ctx.gpu, ctx.dispatch, in2, tOut2.tex);
				Assert::IsTrue(gHop2.carried && !gHop2.expired);

				TdV2Plane gOut1, gOut2;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOut1.tex, w, h, gOut1));
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOut2.tex, w, h, gOut2));

				double maxErr1 = 0.0, maxErr2 = 0.0;
				for (int y = interior.y0; y < interior.y1; ++y)
				{
					// Exclude 2-hop 4x4 Catmull-Rom vertical tap footprint (vy=+0.75 reaches [-2,+4] px over 2 hops).
					if ((y % 10) <= 2 || (y % 10) >= 6)
						continue;
					for (int x = interior.x0; x < interior.x1; ++x)
					{
						maxErr1 = (std::max)(maxErr1, std::fabs(gOut1.at(x, y) - cpuHop1.delta.at(x, y)));
						maxErr2 = (std::max)(maxErr2, std::fabs(gOut2.at(x, y) - cpuHop2.delta.at(x, y)));
					}
				}
				Assert::IsTrue(maxErr1 <= 2.0 / 256.0 && maxErr2 <= 2.0 / 256.0,
					L"Signed-R16 LateCarry Hop 1 & Hop 2 must match CPU within <= 2/256 codes across positive & negative deltas");
				Assert::IsTrue(gOut1.at(32, 4) < -25.0 && gOut1.at(32, 54) > 55.0,
					L"Signed-R16 LateCarry must preserve both negative (-42.75) and positive (+96.5) carried deltas");

				// 2. Native R16 UNORM cleanCodeScale parity vs R32F + Rule-3 wrong curCleanCodeScale = 1.0 negative control.
				TexGuard tSrcR16(ctx.gpu), tLateR16(ctx.gpu), tOutR16(ctx.gpu), tOutWrongScale(ctx.gpu);
				uploadR16Affine(srcClean, 10, tSrcR16);
				uploadR16Affine(lateClean1, 10, tLateR16);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutR16.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOutWrongScale.tex, w, h, fmtR32, true, true, false, true));

				const double scale10 = Native16BridgeCodeScale(10);
				LateCarryGuard gpuR16(ctx.gpu), gpuWrong(ctx.gpu);
				Assert::IsTrue(gpuR16.lc.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 20u, tDelta.tex, tSrcR16.tex, nullptr, scale10, 10));
				Assert::IsTrue(gpuWrong.lc.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 20u, tDelta.tex, tSrcR16.tex, nullptr, scale10, 10));

				GpuLateCarryInput inR16 = in1;
				inR16.seq = 21u; inR16.curCleanTex = tLateR16.tex; inR16.curCleanCodeScale = scale10;
				Assert::IsTrue(gpuR16.lc.OnLateFrameGpu(ctx.gpu, ctx.dispatch, inR16, tOutR16.tex).carried);

				GpuLateCarryInput inWrong = inR16;
				inWrong.curCleanCodeScale = 1.0; // Rule-3 negative control: wrong scale on R16 UNORM
				Assert::IsTrue(gpuWrong.lc.OnLateFrameGpu(ctx.gpu, ctx.dispatch, inWrong, tOutWrongScale.tex).carried);

				TdV2Plane gOutR16, gOutWrong;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOutR16.tex, w, h, gOutR16));
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOutWrongScale.tex, w, h, gOutWrong));

				double maxR16Err = 0.0, maxWrongErr = 0.0;
				for (int y = interior.y0; y < interior.y1; ++y)
				{
					if ((y % 10) <= 1 || (y % 10) >= 8) continue;
					for (int x = interior.x0; x < interior.x1; ++x)
					{
						maxR16Err = (std::max)(maxR16Err, std::fabs(gOutR16.at(x, y) - gOut1.at(x, y)));
						maxWrongErr = (std::max)(maxWrongErr, std::fabs(gOutWrong.at(x, y) - gOut1.at(x, y)));
					}
				}
				Assert::IsTrue(maxR16Err <= 2.0 / 256.0, L"Native R16 UNORM cleanCodeScale must match R32F within <= 2/256 codes");
				Assert::IsTrue(maxWrongErr > 2.0, L"Negative control: wrong curCleanCodeScale=1.0 on R16 UNORM must diverge > 2.0 codes");
			}

			// 3. PROD-05 Red-Green: 12-bit (delta=-320, clean=3200) and 16-bit (delta=+1800, clean=42000).
			const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			struct HighBitCase { int bits; double delta; double srcClean; double lateClean; double stepVar; };
			const HighBitCase cases[2] = {
				{ 12, -320.0, 3200.0, 3600.0, 64000.0 },
				{ 16, +1800.0, 42000.0, 39000.0, 2000000.0 }
			};
			for (const HighBitCase& c : cases)
			{
				TdV2Plane pDelta(w, h, c.delta), pSrc(w, h, c.srcClean), pLate(w, h, c.lateClean);
				LateCarryContext kappa3Ctx{};
				kappa3Ctx.pixelBoundKappa = 3.0;
				TdV2LateCarryController cpuLc;
				cpuLc.OnOnTimeFrame(pDelta, nullptr, &pSrc);
				const LateCarryDecision cpuDec = cpuLc.OnLateFrame(pLate, full, &stillMv, c.stepVar, cw, ch, cellPx, nullptr, &kappa3Ctx);
				Assert::IsTrue(cpuDec.carried);

				TexGuard tDelta(ctx.gpu), tSrc(ctx.gpu), tLate(ctx.gpu), tOut(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tDelta.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tSrc.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tLate.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOut.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tDelta.tex, pDelta));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tSrc.tex, pSrc));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tLate.tex, pLate));

				LateCarryGuard gpuLc(ctx.gpu);
				Assert::IsTrue(gpuLc.lc.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 30u, tDelta.tex, tSrc.tex, nullptr, 1.0, c.bits));
				GpuLateCarryInput in{};
				in.seq = 31u; in.curCleanTex = tLate.tex; in.active = full;
				in.cpuMotion = &stillMv; in.stepTotalVar = c.stepVar; in.pixelBoundKappa = 3.0;
				in.cellPx = cellPx; in.curCleanCodeScale = 1.0; in.sourceBits = c.bits;
				Assert::IsTrue(gpuLc.lc.OnLateFrameGpu(ctx.gpu, ctx.dispatch, in, tOut.tex).carried);

				TdV2Plane gOut;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOut.tex, w, h, gOut));
				const double tol = 2.0 * DepthScale(c.bits) / 256.0;
				const double err = std::fabs(gOut.at(w / 2, h / 2) - cpuDec.delta.at(w / 2, h / 2));
				Assert::IsTrue(err <= tol,
					L"PROD-05: 12/16-bit LateCarry GPU must scale R16 range by DepthScale(sourceBits) without clipping");
			}

			ctx.AssertCleanLog();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Phase2A_Native16BitCodeScaleBridge_LumaBandRingAndChromaEngineParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase2A_Native16BitCodeScaleBridge_LumaBandRingAndChromaEngineParity)
		{
			struct CheckedWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				static void LogCb(void* priv, enum pl_log_level level, const char* msg)
				{
					if (level > PL_LOG_WARN || !priv || !msg)
						return;
					const std::string s(msg);
					if (s.find("Spent ") != std::string::npos &&
					    s.find(" ms ") != std::string::npos &&
					    s.find("(slow!)") != std::string::npos)
						return;
					auto* out = static_cast<std::string*>(priv);
					if (!out->empty())
						out->push_back('\n');
					out->append(s);
				}

				CheckedWarpCtx()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_cb = &LogCb;
					lp.log_priv = &capturedLog;
					log = pl_log_create(PL_API_VER, &lp);
					if (log != nullptr)
					{
						const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
						d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
						if (d3d11 != nullptr)
						{
							gpu = d3d11->gpu;
							if (gpu != nullptr)
								dispatch = pl_dispatch_create(log, gpu);
						}
					}
				}

				~CheckedWarpCtx()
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
					Assert::IsNotNull(log, L"pl_log_create failed");
					Assert::IsNotNull(d3d11, L"pl_d3d11_create failed");
					Assert::IsNotNull(gpu, L"d3d11->gpu is null");
					Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
				}

				void AssertCleanLog() const
				{
					const std::wstring wmsg(capturedLog.begin(), capturedLog.end());
					Assert::IsTrue(capturedLog.empty(),
						(L"Unexpected libplacebo warning/error: " + wmsg).c_str());
				}
			};

			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit TexGuard(pl_gpu g) : gpu(g) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};

			struct LumaGuard
			{
				pl_gpu gpu = nullptr;
				TdV2GpuEngine eng;
				LumaGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
				~LumaGuard() { eng.Release(gpu); }
			};

			struct ChromaGuard
			{
				pl_gpu gpu = nullptr;
				TdV2ChromaGpuEngine eng;
				ChromaGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
				~ChromaGuard() { eng.Release(gpu); }
			};

			CheckedWarpCtx ctx;
			ctx.AssertReady();

			const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R16);
			const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG16);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtR16);
			Assert::IsNotNull(fmtRG16);
			Assert::IsNotNull(fmtRG32);
			Assert::IsNotNull(fmtRGBA32);

			const int w = 96, h = 64;
			const int cw = w / 16, ch = h / 16;
			const ActiveRect lbRect{ 8, 4, 88, 60 };
			const double inScale = Native16BridgeCodeScale(10);
			const double outScale = Native16BridgeCodeUnit(10);
			const double stepU16 = Native16BridgeStepU16(10);

			auto uploadR16 = [&](const TdV2Plane& pl, TexGuard& tg) {
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tg.tex, pl.w, pl.h, fmtR16, true, false, true, false));
				std::vector<uint16_t> buf(pl.v.size(), 0u);
				for (size_t i = 0; i < pl.v.size(); ++i)
				{
					const double q = std::round(kNative16BridgeZeroU16 + pl.v[i] * stepU16);
					buf[i] = static_cast<uint16_t>((std::max)(0.0, (std::min)(65535.0, q)));
				}
				pl_tex_transfer_params xp{};
				xp.tex = tg.tex; xp.ptr = buf.data(); xp.row_pitch = static_cast<size_t>(pl.w) * sizeof(uint16_t);
				Assert::IsTrue(pl_tex_upload(ctx.gpu, &xp));
			};

			auto downloadR16Decoded = [&](pl_tex tex, int pw, int ph) -> TdV2Plane {
				std::vector<uint16_t> buf(static_cast<size_t>(pw) * static_cast<size_t>(ph), 0u);
				pl_tex_transfer_params xp{};
				xp.tex = tex; xp.ptr = buf.data(); xp.row_pitch = static_cast<size_t>(pw) * sizeof(uint16_t);
				Assert::IsTrue(pl_tex_download(ctx.gpu, &xp));
				TdV2Plane out(pw, ph, 0.0);
				for (size_t i = 0; i < buf.size(); ++i)
					out.v[i] = static_cast<double>(buf[i]) / stepU16;
				return out;
			};

			auto renderScene = [&](double sx, double sy, double atten) -> TdV2Plane {
				TdV2Plane p(w, h, 64.0);
				for (int y = lbRect.y0; y < lbRect.y1; ++y)
				{
					for (int x = lbRect.x0; x < lbRect.x1; ++x)
					{
						const double px = static_cast<double>(x) - sx;
						const double py = static_cast<double>(y) - sy;
						p.at(x, y) = 480.0 + atten * (
							42.0 * std::sin(2.0 * 3.14159265358979323846 * px / 11.0) * std::cos(2.0 * 3.14159265358979323846 * py / 9.5) +
							16.0 * std::cos(2.0 * 3.14159265358979323846 * (px / 4.8 + py / 5.2)));
					}
				}
				return p;
			};

			const TdV2Plane curY = renderScene(0.0, 0.0, 0.45);
			const TdV2Plane prevY = renderScene(0.5, -0.25, 1.0);
			const TdV2Plane nextY = renderScene(-0.5, 0.25, 1.0);
			const CellMotionField mvPrev = CellMotionField::Uniform(cw, ch, 0.5, -0.25, 0.5, -0.25, RegionMotionClass::Camera);
			const CellMotionField mvNext = CellMotionField::Uniform(cw, ch, -0.5, 0.25, -0.5, 0.25, RegionMotionClass::Camera);

			TexGuard tCur(ctx.gpu), tPrev(ctx.gpu), tNext(ctx.gpu), tOut(ctx.gpu);
			uploadR16(curY, tCur);
			uploadR16(prevY, tPrev);
			uploadR16(nextY, tNext);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOut.tex, w, h, fmtR16, true, true, false, true));

			VpSkeleton::PlTexBackend backend(ctx.gpu);
			auto runLumaMode = [&](const Config& cfg, bool withRefs, bool warmRing, double useInScale, TdV2Plane& outGpu, TdV2Plane& outCpu, uint64_t& ringHits) {
				FrameProcessInput ci{};
				ci.seq = 10u; ci.receivedY = curY; ci.cleanY = curY; ci.hasCleanSplit = true;
				ci.activeRect = lbRect; ci.hasStepPrior = true; ci.estimatedStepDelta = 28.0;
				if (withRefs)
				{
					ci.prevPeak = { &prevY, &mvPrev, false };
					ci.nextPeak = { &nextY, &mvNext, false };
				}
				outCpu = TdV2ReferenceEngine(cfg).ProcessFrame(ci).outputY;

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));
				LumaGuard gEng(ctx.gpu, cfg);
				if (warmRing)
				{
					arena.BeginFrame();
					Assert::IsTrue(gEng.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 9u, tPrev.tex, lbRect, 10, &arena, useInScale));
					Assert::IsTrue(gEng.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 11u, tNext.tex, lbRect, 10, &arena, useInScale));
				}
				GpuFrameInput gi{};
				gi.seq = 10u; gi.w = w; gi.h = h; gi.activeRect = lbRect;
				gi.receivedYTex = tCur.tex; gi.cleanYTex = tCur.tex; gi.hasCleanSplit = true;
				gi.inputCodeScale = useInScale; gi.outputCodeScale = outScale;
				gi.hasStepPrior = true; gi.estimatedStepDelta = 28.0;
				if (withRefs)
				{
					gi.prevPeak.cleanTex = tPrev.tex; gi.prevPeak.cleanSeq = 9u; gi.prevPeak.motion = &mvPrev;
					gi.nextPeak.cleanTex = tNext.tex; gi.nextPeak.cleanSeq = 11u; gi.nextPeak.motion = &mvNext;
				}
				GpuFrameOutput go{};
				go.outputYTex = tOut.tex;
				arena.BeginFrame();
				Assert::IsTrue(gEng.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &arena) && go.succeeded);
				ringHits = go.bandRingHits;
				outGpu = downloadR16Decoded(tOut.tex, w, h);
			};

			auto checkLumaParity = [&](const TdV2Plane& g, const TdV2Plane& c, const wchar_t* label) {
				double maxActive = 0.0, maxBorder = 0.0;
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double d = std::fabs(g.at(x, y) - c.at(x, y));
						if (x >= lbRect.x0 && x < lbRect.x1 && y >= lbRect.y0 && y < lbRect.y1)
							maxActive = (std::max)(maxActive, d);
						else
							maxBorder = (std::max)(maxBorder, d);
					}
				}
				Assert::IsTrue(maxActive <= 0.55, label);
				Assert::AreEqual(0.0, maxBorder, 1e-6, L"Letterbox border must have 0 LSB drift under native R16 bridge");
			};

			TdV2Plane gOut, cOut;
			uint64_t hits = 0;

			// (a) K = 0 kPassSeedCopy
			Config cfgRef = MakePreset(Preset::Reference, Mode::On);
			runLumaMode(cfgRef, false, false, inScale, gOut, cOut, hits);
			checkLumaParity(gOut, cOut, L"K=0 native R16 bridge must match CPU within <= 0.55 LSB");

			// (b) Preset::Reference K = 2
			runLumaMode(cfgRef, true, false, inScale, gOut, cOut, hits);
			checkLumaParity(gOut, cOut, L"Reference K=2 native R16 bridge must match CPU within <= 0.55 LSB");

			// (c) Preset::RealTime + PrecomputeBandRingFrame(..., inputCodeScale)
			// C22/AUD-06/SEAM-10 contract: bandRing_ commutes safely with still zero-motion refs (nonzero CPU motion
			// legally routes to warp-fallback, covered by subtests (b)/(d)). Verify warm bandRing_ hit + native R16 parity.
			Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
			cfgRt.enableNorm16RealTimeBands = false;
			cfgRt.enableBandRingCache = true;
			{
				const TdV2Plane prevStillY = renderScene(0.0, 0.0, 1.0);
				const TdV2Plane nextStillY = renderScene(0.0, 0.0, 1.0);
				const CellMotionField mvStill = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				TexGuard tPrevStill(ctx.gpu), tNextStill(ctx.gpu);
				uploadR16(prevStillY, tPrevStill);
				uploadR16(nextStillY, tNextStill);

				FrameProcessInput ciStill{};
				ciStill.seq = 10u; ciStill.receivedY = curY; ciStill.cleanY = curY; ciStill.hasCleanSplit = true;
				ciStill.activeRect = lbRect; ciStill.hasStepPrior = true; ciStill.estimatedStepDelta = 28.0;
				ciStill.prevPeak = { &prevStillY, &mvStill, false };
				ciStill.nextPeak = { &nextStillY, &mvStill, false };
				cOut = TdV2ReferenceEngine(cfgRt).ProcessFrame(ciStill).outputY;

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arenaRt(backend);
				Assert::IsTrue(arenaRt.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgRt), VpSkeleton::Tier::T2)));
				LumaGuard gEngRt(ctx.gpu, cfgRt);
				arenaRt.BeginFrame();
				Assert::IsTrue(gEngRt.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 9u, tPrevStill.tex, lbRect, 10, &arenaRt, inScale));
				Assert::IsTrue(gEngRt.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 11u, tNextStill.tex, lbRect, 10, &arenaRt, inScale));

				GpuFrameInput giStill{};
				giStill.seq = 10u; giStill.w = w; giStill.h = h; giStill.activeRect = lbRect;
				giStill.receivedYTex = tCur.tex; giStill.cleanYTex = tCur.tex; giStill.hasCleanSplit = true;
				giStill.inputCodeScale = inScale; giStill.outputCodeScale = outScale;
				giStill.hasStepPrior = true; giStill.estimatedStepDelta = 28.0;
				giStill.prevPeak.cleanTex = tPrevStill.tex; giStill.prevPeak.cleanSeq = 9u; giStill.prevPeak.motion = &mvStill;
				giStill.nextPeak.cleanTex = tNextStill.tex; giStill.nextPeak.cleanSeq = 11u; giStill.nextPeak.motion = &mvStill;
				GpuFrameOutput goStill{};
				goStill.outputYTex = tOut.tex;
				arenaRt.BeginFrame();
				Assert::IsTrue(gEngRt.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giStill, goStill, &arenaRt) && goStill.succeeded);
				hits = goStill.bandRingHits;
				gOut = downloadR16Decoded(tOut.tex, w, h);
			}
			Assert::IsTrue(hits >= 2u, L"PrecomputeBandRingFrame(..., inputCodeScale) must warm bandRing_ for both refs");
			checkLumaParity(gOut, cOut, L"RealTime + PrecomputeBandRingFrame native R16 bridge must match CPU within <= 0.55 LSB");

			// (d) realTimeLmOnly = true
			Config cfgLm = cfgRt;
			cfgLm.realTimeLmOnly = true;
			runLumaMode(cfgLm, true, false, inScale, gOut, cOut, hits);
			checkLumaParity(gOut, cOut, L"realTimeLmOnly native R16 bridge must match CPU within <= 0.55 LSB");

			// (e) Rule-3 negative control: mismatched inputCodeScale = 1.0 on R16 UNORM collapses > 100 codes.
			TdV2Plane gBad, cBad;
			runLumaMode(cfgRef, true, false, 1.0, gBad, cBad, hits);
			double maxBad = 0.0;
			for (int y = lbRect.y0; y < lbRect.y1; ++y)
				for (int x = lbRect.x0; x < lbRect.x1; ++x)
					maxBad = (std::max)(maxBad, std::fabs(gBad.at(x, y) - cBad.at(x, y)));
			Assert::IsTrue(maxBad > 100.0, L"Negative control: mismatched inputCodeScale=1.0 on R16 UNORM must diverge > 100 codes");

			// (f) Chroma engine RG16 UNORM inputCodeScale parity on Yuv420 and Yuv422.
			const ChromaSubsampling subModes[2] = { ChromaSubsampling::Yuv420, ChromaSubsampling::Yuv422 };
			const DeliveredChromaFormat delivModes[2] = { DeliveredChromaFormat::Yuv420, DeliveredChromaFormat::Yuv422 };
			for (int mi = 0; mi < 2; ++mi)
			{
				const int subX = 2;
				const int subY = (subModes[mi] == ChromaSubsampling::Yuv420) ? 2 : 1;
				const int cW = w / subX, cH = h / subY;
				TdV2Plane curCb(cW, cH, 512.0), curCr(cW, cH, 512.0), refCb(cW, cH, 512.0), refCr(cW, cH, 512.0);
				for (int y = 0; y < cH; ++y)
				{
					for (int x = 0; x < cW; ++x)
					{
						const double s1 = 26.0 * std::sin(2.0 * 3.14159265358979323846 * x / 10.0);
						const double s2 = -22.0 * std::cos(2.0 * 3.14159265358979323846 * y / 9.0);
						refCb.at(x, y) = 512.0 + s1;
						refCr.at(x, y) = 512.0 + s2;
						curCb.at(x, y) = 512.0 + 0.4 * s1;
						curCr.at(x, y) = 512.0 + 0.4 * s2;
					}
				}
				auto uploadRG16 = [&](const TdV2Plane& cb, const TdV2Plane& cr, TexGuard& tg) {
					Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tg.tex, cW, cH, fmtRG16, true, false, true, false));
					std::vector<uint16_t> buf(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 2u, 0u);
					for (size_t i = 0; i < cb.v.size(); ++i)
					{
						buf[2u * i + 0u] = static_cast<uint16_t>((std::max)(0.0, (std::min)(65535.0, std::round(kNative16BridgeZeroU16 + cb.v[i] * stepU16))));
						buf[2u * i + 1u] = static_cast<uint16_t>((std::max)(0.0, (std::min)(65535.0, std::round(kNative16BridgeZeroU16 + cr.v[i] * stepU16))));
					}
					pl_tex_transfer_params xp{};
					xp.tex = tg.tex; xp.ptr = buf.data(); xp.row_pitch = static_cast<size_t>(cW) * 2u * sizeof(uint16_t);
					Assert::IsTrue(pl_tex_upload(ctx.gpu, &xp));
				};

				TexGuard tChCur(ctx.gpu), tChRef(ctx.gpu), tChDelta(ctx.gpu), tChOutUv(ctx.gpu);
				uploadRG16(curCb, curCr, tChCur);
				uploadRG16(refCb, refCr, tChRef);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tChDelta.tex, cW, cH, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tChOutUv.tex, cW, cH, fmtRGBA32, true, true, false, true));

				const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				Config chCfg = MakePreset(Preset::Reference, Mode::On);
				chCfg.enableNorm16RealTimeBands = false;
				chCfg.enableHalfResChromaL = false;

				ChromaProcessInput cIn{};
				cIn.seq = static_cast<uint64_t>(50 + mi);
				cIn.lumaW = w; cIn.lumaH = h;
				cIn.codedSubsampling = subModes[mi];
				cIn.deliveredFormat = delivModes[mi];
				cIn.gridStatus = ChromaGridStatus::Identified;
				cIn.activeRect = lbRect;
				cIn.receivedCb = curCb; cIn.receivedCr = curCr;
				cIn.hasCleanSplit = true; cIn.cleanCb = curCb; cIn.cleanCr = curCr;
				cIn.prevPeak.cleanCb = &refCb; cIn.prevPeak.cleanCr = &refCr; cIn.prevPeak.lumaMotion = &stillMf;
				cIn.hasStepPrior = true; cIn.estimatedStepDelta = 24.0;
				const ChromaProcessResult chCpu = TdV2ChromaEngine(chCfg).ProcessFrame(cIn);

				ChromaGpuInput gIn{};
				gIn.seq = cIn.seq; gIn.lumaW = w; gIn.lumaH = h;
				gIn.codedSubsampling = subModes[mi]; gIn.deliveredFormat = delivModes[mi];
				gIn.gridStatus = ChromaGridStatus::Identified; gIn.activeRect = lbRect;
				gIn.receivedTex = tChCur.tex; gIn.cleanUvTex = tChCur.tex; gIn.hasCleanSplit = true;
				gIn.inputCodeScale = inScale;
				gIn.prevPeak.cleanUvTex = tChRef.tex; gIn.prevPeak.lumaMotion = &stillMf;
				gIn.hasStepPrior = true; gIn.estimatedStepDelta = 24.0;
				ChromaGpuOutput gOutCh{};
				gOutCh.outCodedDeltaTex = tChDelta.tex;
				gOutCh.outDeliveredUvTex = tChOutUv.tex;

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> chArena(backend);
				Assert::IsTrue(chArena.Reserve(VpSkeleton::PlanArena(
					TdV2ChromaGpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, subModes[mi], delivModes[mi], chCfg), VpSkeleton::Tier::T1)));
				ChromaGuard chGpu(ctx.gpu, chCfg);
				chArena.BeginFrame();
				Assert::IsTrue(chGpu.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gIn, gOutCh, &chArena) && gOutCh.succeeded);

				std::vector<float> rgba(static_cast<size_t>(cW) * static_cast<size_t>(cH) * 4u, 0.0f);
				pl_tex_transfer_params xp{};
				xp.tex = tChOutUv.tex; xp.ptr = rgba.data(); xp.row_pitch = static_cast<size_t>(cW) * 4u * sizeof(float);
				Assert::IsTrue(pl_tex_download(ctx.gpu, &xp));
				double maxChErr = 0.0;
				for (size_t i = 0; i < curCb.v.size(); ++i)
				{
					maxChErr = (std::max)(maxChErr, std::fabs(static_cast<double>(rgba[4u * i + 0u]) - chCpu.outputCb.v[i]));
					maxChErr = (std::max)(maxChErr, std::fabs(static_cast<double>(rgba[4u * i + 1u]) - chCpu.outputCr.v[i]));
				}
				Assert::IsTrue(maxChErr <= 0.55, L"Chroma RG16 UNORM inputCodeScale must match FP64 CPU within <= 0.55 LSB");
			}

			ctx.AssertCleanLog();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Phase2A_FtzSafeR32fDeltaBitPack_PocsSwitch_AndCellPx32SmoothGuardParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase2A_FtzSafeR32fDeltaBitPack_PocsSwitch_AndCellPx32SmoothGuardParity)
		{
			struct CheckedWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				static void LogCb(void* priv, enum pl_log_level level, const char* msg)
				{
					if (level > PL_LOG_WARN || !priv || !msg)
						return;
					const std::string s(msg);
					if (s.find("Spent ") != std::string::npos &&
					    s.find(" ms ") != std::string::npos &&
					    s.find("(slow!)") != std::string::npos)
						return;
					auto* out = static_cast<std::string*>(priv);
					if (!out->empty())
						out->push_back('\n');
					out->append(s);
				}

				CheckedWarpCtx()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_cb = &LogCb;
					lp.log_priv = &capturedLog;
					log = pl_log_create(PL_API_VER, &lp);
					if (log != nullptr)
					{
						const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
						d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
						if (d3d11 != nullptr)
						{
							gpu = d3d11->gpu;
							if (gpu != nullptr)
								dispatch = pl_dispatch_create(log, gpu);
						}
					}
				}

				~CheckedWarpCtx()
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
					Assert::IsNotNull(log, L"pl_log_create failed");
					Assert::IsNotNull(d3d11, L"pl_d3d11_create failed");
					Assert::IsNotNull(gpu, L"d3d11->gpu is null");
					Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
				}

				void AssertCleanLog() const
				{
					const std::wstring wmsg(capturedLog.begin(), capturedLog.end());
					Assert::IsTrue(capturedLog.empty(),
						(L"Unexpected libplacebo warning/error: " + wmsg).c_str());
				}
			};

			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit TexGuard(pl_gpu g) : gpu(g) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};

			struct LumaGuard
			{
				pl_gpu gpu = nullptr;
				TdV2GpuEngine eng;
				LumaGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
				~LumaGuard() { eng.Release(gpu); }
			};

			CheckedWarpCtx ctx;
			ctx.AssertReady();

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			Assert::IsNotNull(fmtR32);
			Assert::IsNotNull(fmtRG32);
			VpSkeleton::PlTexBackend backend(ctx.gpu);

			auto maxAbsDiff = [](const TdV2Plane& a, const TdV2Plane& b) -> double {
				double m = 0.0;
				for (size_t i = 0; i < a.v.size(); ++i)
					m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
				return m;
			};

			// 1. FTZ-safe R32F 2-LSB deltaScratch on 70x54 letterbox {4, 2, 66, 52} with tdDeltaTex=nullptr,
			//    cellProjIterations=0, enableSmoothLayer4Guard=true, covering exact 0, subnormal 1e-38,
			//    negative powers of two (-1, -2, -4), fl=1 (cellsLimited), and fl=2 (edgeMapTex NaN closure).
			{
				const int w = 70, h = 54;
				const int cw = (w + 15) / 16, ch = (h + 15) / 16;
				const ActiveRect lb{ 4, 2, 66, 52 };
				const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

				TdV2Plane curClean(w, h, 400.0), refClean(w, h, 400.0), curRec(w, h, 400.0), edgePlane(w, h, 0.25);
				std::mt19937 rng(20261225u);
				std::normal_distribution<double> gr(0.0, 3.0);
				for (int y = lb.y0; y < lb.y1; ++y)
				{
					for (int x = lb.x0; x < lb.x1; ++x)
					{
						double d = 0.0;
						if (x < 16) d = 0.0;
						else if (x < 24) d = 1e-38;
						else if (x < 34) d = -1.0;
						else if (x < 44) d = -2.0;
						else if (x < 54) d = -4.0;
						else d = 14.0 * std::sin(0.5 * x) * std::cos(0.4 * y);
						refClean.at(x, y) = 400.0 + d;
						curClean.at(x, y) = 400.0;
						curRec.at(x, y) = curClean.at(x, y) + gr(rng);
					}
				}
				edgePlane.at(36, 26) = std::numeric_limits<double>::quiet_NaN(); // triggers fl = 2 NaN closure

				Config cfg = MakePreset(Preset::RealTime, Mode::On);
				cfg.enableNorm16RealTimeBands = false;
				cfg.enableBandRingCache = false;
				cfg.cellProjIterations = 0;
				cfg.enableSmoothLayer4Guard = true;
				cfg.enableRegionTailoring = true;
				cfg.pixelBoundKappa = 0.5; // triggers fl = 1 (cellsLimited)

				FrameProcessInput ci{};
				ci.seq = 1u; ci.receivedY = curRec; ci.cleanY = curClean; ci.hasCleanSplit = true;
				ci.activeRect = lb; ci.prevPeak = { &refClean, &stillMv, false };
				ci.hasStepPrior = true; ci.estimatedStepDelta = 6.0;
				ci.retainedGrainVar.assign(static_cast<size_t>(cw * ch), 9.0);
				ci.edgeMapPlane = &edgePlane;
				StandInRegistry siCpu, siGpu;
				const FrameProcessResult cpuRes = TdV2ReferenceEngine(cfg).ProcessFrame(ci, &siCpu);

				TexGuard tRec(ctx.gpu), tClean(ctx.gpu), tRef(ctx.gpu), tEdge(ctx.gpu), tOut(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRec.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tClean.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRef.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tEdge.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOut.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRec.tex, curRec));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tClean.tex, curClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRef.tex, refClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tEdge.tex, edgePlane));

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));
				LumaGuard gEng(ctx.gpu, cfg);
				GpuFrameInput gi{};
				gi.seq = 1u; gi.w = w; gi.h = h; gi.activeRect = lb;
				gi.receivedYTex = tRec.tex; gi.cleanYTex = tClean.tex; gi.hasCleanSplit = true;
				gi.prevPeak.cleanTex = tRef.tex; gi.prevPeak.motion = &stillMv;
				gi.hasStepPrior = true; gi.estimatedStepDelta = 6.0;
				gi.retainedGrainVar = ci.retainedGrainVar;
				gi.edgeMapTex = tEdge.tex;
				GpuFrameOutput go{};
				go.outputYTex = tOut.tex;
				go.tdDeltaTex = nullptr;
				arena.BeginFrame();
				Assert::IsTrue(gEng.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &arena, &siGpu) && go.succeeded);

				TdV2Plane gOut;
				Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOut.tex, w, h, gOut));
				for (double v : gOut.v)
					Assert::IsTrue(std::isfinite(v), L"FTZ-safe R32F deltaScratch must produce 100% finite outputs");
				Assert::IsTrue(siCpu.IsActive(StandInKind::NonFiniteClosure) && siGpu.IsActive(StandInKind::NonFiniteClosure),
					L"NaN in edgeMapTex must engage NonFiniteClosure (fl = 2) on both CPU and GPU");
				Assert::IsTrue(maxAbsDiff(cpuRes.outputY, gOut) <= 1e-3,
					L"FTZ-safe R32F 2-LSB deltaScratch on 70x54 letterbox must match CPU within <= 1e-3");
			}

			// 2. cellPx = 32 (!sameCleanRec): live-switch privDeltaPocsScratch_ (cellProjIterations 0 -> 2 + tdDeltaTex -> 0, PROD-24)
			//    + enableSmoothLayer4Guard = false negative control.
			{
				const int w = 96, h = 64, cellPx = 32;
				const int cw = w / cellPx, ch = h / cellPx; // 3x2 cells
				const ActiveRect full = ActiveRect::Full(w, h);
				const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

				TdV2Plane refClean(w, h, 420.0), curClean(w, h, 420.0), curRec(w, h, 420.0);
				std::mt19937 rng32(20261232u);
				std::normal_distribution<double> gr(0.0, 1.5);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double lowSig = 28.0 * std::sin(2.0 * 3.14159265358979323846 * x / 18.0);
						const double hfRow = ((y & 1) == 0 ? 1.0 : -1.0) * 8.0;
						refClean.at(x, y) = 420.0 + lowSig;
						curClean.at(x, y) = 420.0 + 0.5 * lowSig + hfRow;
						curRec.at(x, y) = curClean.at(x, y) + ((y & 1) == 0 ? 1.5 : -1.5) + 0.1 * gr(rng32);
					}
				}
				// Strongly varying per-cell retainedGrainVar (at grainCellPx = cellPx = 32) so smooth Layer-4 guard eliminates the x=31|32 cell seam.
				std::vector<double> rgv(static_cast<size_t>(cw * ch), 0.0);
				for (int cy = 0; cy < ch; ++cy)
					for (int cx = 0; cx < cw; ++cx)
						rgv[static_cast<size_t>(cy * cw + cx)] = ((cx + cy) & 1) ? 80.0 : 0.0;

				Config cfg0 = MakePreset(Preset::RealTime, Mode::On);
				cfg0.cellPx = cellPx;
				cfg0.grainCellPx = cellPx;
				cfg0.enableNorm16RealTimeBands = false;
				cfg0.enableBandRingCache = false;
				cfg0.enableFocusMapBokehGate = false;
				cfg0.cellProjIterations = 0;
				cfg0.enableSmoothLayer4Guard = true;
				cfg0.estimator = VarianceEstimator::A2_RoundingCells;
				cfg0.pixelBoundKappa = 2.5;

				Config cfgPocs = cfg0;
				cfgPocs.cellProjIterations = 2;

				Config cfgNoSmooth = cfg0;
				cfgNoSmooth.enableSmoothLayer4Guard = false;

				TexGuard tRec(ctx.gpu), tClean(ctx.gpu), tRef(ctx.gpu), tOut(ctx.gpu), tDelta(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRec.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tClean.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tRef.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOut.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tDelta.tex, w, h, fmtRG32, true, true, false, true));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRec.tex, curRec));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tClean.tex, curClean));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, tRef.tex, refClean));

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgPocs), VpSkeleton::Tier::T2)));
				LumaGuard gEng(ctx.gpu, cfg0);

				auto runSwitchStep = [&](const Config& c, pl_tex optDeltaTex, uint64_t seq) -> TdV2Plane {
					gEng.eng.SetConfig(c);
					FrameProcessInput ci{};
					ci.seq = seq; ci.receivedY = curRec; ci.cleanY = curClean; ci.hasCleanSplit = true;
					ci.activeRect = full; ci.prevPeak = { &refClean, &stillMv, false };
					ci.hasStepPrior = true; ci.estimatedStepDelta = 36.0; ci.retainedGrainVar = rgv;
					const FrameProcessResult cRes = TdV2ReferenceEngine(c).ProcessFrame(ci);

					GpuFrameInput gi{};
					gi.seq = seq; gi.w = w; gi.h = h; gi.activeRect = full;
					gi.receivedYTex = tRec.tex; gi.cleanYTex = tClean.tex; gi.hasCleanSplit = true;
					gi.prevPeak.cleanTex = tRef.tex; gi.prevPeak.motion = &stillMv;
					gi.hasStepPrior = true; gi.estimatedStepDelta = 36.0; gi.retainedGrainVar = rgv;
					GpuFrameOutput go{};
					go.outputYTex = tOut.tex;
					go.tdDeltaTex = optDeltaTex;
					arena.BeginFrame();
					const bool procOk = gEng.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &arena);
					const std::string diagStr = "ProcessFrameGpu failed (seq=" + std::to_string(seq) +
						", lastError='" + go.lastError + "', log='" + ctx.capturedLog + "')";
					const std::wstring wDiagStr(diagStr.begin(), diagStr.end());
					Assert::IsTrue(procOk && go.succeeded, wDiagStr.c_str());
					TdV2Plane gOut;
					Assert::IsTrue(Detail::DownloadPlaneR32F(ctx.gpu, tOut.tex, w, h, gOut));
					Assert::IsTrue(maxAbsDiff(cRes.outputY, gOut) <= 1e-3,
						L"PROD-24: cellPx=32 live POCS/tdDeltaTex switch must match CPU within <= 1e-3");
					return gOut;
				};

				const TdV2Plane outStep0 = runSwitchStep(cfg0, nullptr, 1u);
				(void)runSwitchStep(cfgPocs, tDelta.tex, 2u); // Live switch to POCS=2 + tdDeltaTex (PROD-24!)
				const TdV2Plane outStepBack = runSwitchStep(cfg0, nullptr, 3u); // Live switch back to POCS=0
				Assert::IsTrue(maxAbsDiff(outStep0, outStepBack) <= 1e-5,
					L"Live switch back to cellProjIterations=0 must restore identical output");

				// Rule-3 negative control: enableSmoothLayer4Guard = false increases cross-cell boundary step.
				const TdV2Plane outNoSmooth = runSwitchStep(cfgNoSmooth, nullptr, 4u);
				auto boundaryDeltaStep = [&](const TdV2Plane& out) -> double {
					double s = 0.0;
					for (int y = 4; y < h - 4; ++y)
					{
						const double dL = out.at(31, y) - curRec.at(31, y);
						const double dR = out.at(32, y) - curRec.at(32, y);
						s += std::fabs(dR - dL);
					}
					return s;
				};
				Assert::IsTrue(boundaryDeltaStep(outStep0) < boundaryDeltaStep(outNoSmooth),
					L"enableSmoothLayer4Guard=true must reduce cross-cell boundary step vs enableSmoothLayer4Guard=false");
			}

			ctx.AssertCleanLog();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Phase2AB_Auto4k60Controller_BandRingFlush_And_P1WarpFineDownParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Phase2AB_Auto4k60Controller_BandRingFlush_And_P1WarpFineDownParity)
		{
			struct CheckedWarpCtx
			{
				std::string capturedLog;
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;

				static void LogCb(void* priv, enum pl_log_level level, const char* msg)
				{
					if (level > PL_LOG_WARN || !priv || !msg)
						return;
					const std::string s(msg);
					if (s.find("Spent ") != std::string::npos &&
					    s.find(" ms ") != std::string::npos &&
					    s.find("(slow!)") != std::string::npos)
						return;
					auto* out = static_cast<std::string*>(priv);
					if (!out->empty())
						out->push_back('\n');
					out->append(s);
				}

				CheckedWarpCtx()
				{
					pl_log_params lp = pl_log_default_params;
					lp.log_level = PL_LOG_WARN;
					lp.log_cb = &LogCb;
					lp.log_priv = &capturedLog;
					log = pl_log_create(PL_API_VER, &lp);
					if (log != nullptr)
					{
						const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
						d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
						if (d3d11 != nullptr)
						{
							gpu = d3d11->gpu;
							if (gpu != nullptr)
								dispatch = pl_dispatch_create(log, gpu);
						}
					}
				}

				~CheckedWarpCtx()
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
					Assert::IsNotNull(log, L"pl_log_create failed");
					Assert::IsNotNull(d3d11, L"pl_d3d11_create failed");
					Assert::IsNotNull(gpu, L"d3d11->gpu is null");
					Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
				}

				void AssertCleanLog() const
				{
					const std::wstring wmsg(capturedLog.begin(), capturedLog.end());
					Assert::IsTrue(capturedLog.empty(),
						(L"Unexpected libplacebo warning/error: " + wmsg).c_str());
				}
			};

			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				explicit TexGuard(pl_gpu g) : gpu(g) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			};

			struct LumaGuard
			{
				pl_gpu gpu = nullptr;
				TdV2GpuEngine eng;
				LumaGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
				~LumaGuard() { eng.Release(gpu); }
			};

			// 1. ResolveAdaptiveKCap: 3840x2160 @ 60 Hz, activeTileFraction = 0.80 vs Rule-3 controls (0.50, 24 Hz, 1440p).
			{
				Config cfg60 = MakeRealTime4k60Preset(Mode::On);
				cfg60.sourceHz = 60.0;
				CoverageAdaptiveKState st{};
				const AdaptiveKDecision dOn = ResolveAdaptiveKCap(cfg60, 3840, 2160, 3, false, 0.80, st, true);
				Assert::IsTrue(dOn.auto4k60Active && dOn.auto4k60LmOnlyActive,
					L"4K60 with activeTileFraction=0.80 must activate auto4k60LmOnlyActive");

				// Rule-3 negative control 1: letterboxed activeTileFraction <= 0.50
				CoverageAdaptiveKState stLb{};
				const AdaptiveKDecision dLb = ResolveAdaptiveKCap(cfg60, 3840, 2160, 3, false, 0.50, stLb, true);
				Assert::IsFalse(dLb.auto4k60LmOnlyActive,
					L"Negative control: activeTileFraction=0.50 must keep auto4k60LmOnlyActive == false");

				// Rule-3 negative control 2: 24 Hz
				Config cfg24 = cfg60;
				cfg24.sourceHz = 24.0;
				CoverageAdaptiveKState st24{};
				const AdaptiveKDecision d24 = ResolveAdaptiveKCap(cfg24, 3840, 2160, 3, false, 0.80, st24, true);
				Assert::IsFalse(d24.auto4k60LmOnlyActive,
					L"Negative control: 24 Hz must keep auto4k60LmOnlyActive == false");

				// Rule-3 negative control 3: 2560x1440
				CoverageAdaptiveKState st1440{};
				const AdaptiveKDecision d1440 = ResolveAdaptiveKCap(cfg60, 2560, 1440, 3, false, 0.80, st1440, true);
				Assert::IsFalse(d1440.auto4k60LmOnlyActive,
					L"Negative control: 2560x1440 must keep auto4k60LmOnlyActive == false");
			}

			CheckedWarpCtx ctx;
			ctx.AssertReady();

			const pl_fmt fmtR32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
			Assert::IsNotNull(fmtR32);
			VpSkeleton::PlTexBackend backend(ctx.gpu);

			// 2. Live bandRing_ 4K flush (PROD-06) + compactBands toggle + topSigma invalidation (PROD-25).
			{
				const int w = 64, h = 64;
				const ActiveRect full = ActiveRect::Full(w, h);
				Config cfg = MakeRealTime4k60Preset(Mode::On);
				cfg.disableBandRingAt4k = true;
				cfg.enableBandRingCache = true;
				cfg.enableCarryForward = false;

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));

				TdV2Plane p64(w, h, 420.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						p64.at(x, y) = 420.0 + 30.0 * std::sin(0.4 * x) * std::cos(0.35 * y);

				TexGuard t64(ctx.gpu), t4k(ctx.gpu), tOut64(ctx.gpu);
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, t64.tex, w, h, fmtR32, true, false, true, false));
				Assert::IsTrue(Detail::UploadPlaneR32F(ctx.gpu, t64.tex, p64));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, tOut64.tex, w, h, fmtR32, true, true, false, true));
				Assert::IsTrue(Detail::EnsureTex(ctx.gpu, t4k.tex, 3840, 2160, fmtR32, true, false, false, false));

				LumaGuard gEng(ctx.gpu, cfg);
				arena.BeginFrame();
				Assert::IsTrue(gEng.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 100u, t64.tex, full, 10, &arena));
				const uint64_t bytesWarm64 = gEng.eng.AllocatedPersistentLumaVramBytes();
				Assert::IsTrue(bytesWarm64 > 0u, L"Warm 64x64 bandRing_ must allocate persistent VRAM");

				// PROD-25: changing hBandTopSigma must invalidate cached bandRing_ slot and re-precompute cleanly.
				Config cfgTop = cfg;
				cfgTop.hBandTopSigma = 0.75;
				gEng.eng.SetConfig(cfgTop);
				arena.BeginFrame();
				Assert::IsTrue(gEng.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 100u, t64.tex, full, 10, &arena));
				Assert::IsTrue(gEng.eng.HasWarmBandRingFrame(100u, t64.tex, 10, full),
					L"PROD-25: PrecomputeBandRingFrame must re-precompute slot 100 after hBandTopSigma change");

				// PROD-06 (compactBands toggle): switching enableHalfResLowBandSplit must not co-retain opposite textures.
				Config cfgNonCompact = cfg;
				cfgNonCompact.enableHalfResLowBandSplit = false;
				cfgNonCompact.enableNorm16RealTimeBands = false;
				gEng.eng.SetConfig(cfgNonCompact);
				const CellMotionField stillMv = CellMotionField::Uniform(4, 4, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
				GpuFrameInput gi64{};
				gi64.seq = 101u; gi64.w = w; gi64.h = h; gi64.activeRect = full;
				gi64.receivedYTex = t64.tex; gi64.cleanYTex = t64.tex; gi64.hasCleanSplit = true;
				gi64.prevPeak.cleanTex = t64.tex; gi64.prevPeak.cleanSeq = 100u; gi64.prevPeak.motion = &stillMv;
				gi64.hasStepPrior = true; gi64.estimatedStepDelta = 12.0;
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arenaNonCompact(backend);
				Assert::IsTrue(arenaNonCompact.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgNonCompact), VpSkeleton::Tier::T2)));
				GpuFrameOutput go64{};
				go64.outputYTex = tOut64.tex;
				arenaNonCompact.BeginFrame();
				Assert::IsTrue(gEng.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi64, go64, &arenaNonCompact) && go64.succeeded);
				const uint64_t bytesAfterNonCompact = gEng.eng.AllocatedPersistentLumaVramBytes();
				const uint64_t estNonCompact = TdV2GpuEngine::EstimatedPersistentVramBytes(
					w, h, 16, Detail::BandStoragePreset(cfgNonCompact), false, false, false, false, false, false, false, true, false, false, true, true);
				Assert::IsTrue(bytesAfterNonCompact <= estNonCompact,
					L"PROD-06: compactBands toggle must destroy opposite bandRing_ handles without exceeding persistent estimate");

				// PROD-06 (4K flush): transitioning to 3840x2160 with disableBandRingAt4k=true must flush 64x64 bandRing_ to 0 B.
				gEng.eng.SetConfig(cfg);
				Assert::IsFalse(gEng.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 200u, t4k.tex, ActiveRect::Full(3840, 2160), 10, &arena));
				Assert::IsFalse(gEng.eng.HasWarmBandRingFrame(100u, t64.tex, 10, full),
					L"PROD-06: 4K transition with disableBandRingAt4k=true must flush stale 64x64 bandRing_ slots");
				const uint64_t bytesAfter4kFlush = gEng.eng.AllocatedPersistentLumaVramBytes();
				const uint64_t estNoRing64 = TdV2GpuEngine::EstimatedPersistentVramBytes(
					w, h, 16, Preset::RealTime, false, false, false, false, false, false, false, false, true, false, true, true);
				Assert::IsTrue(bytesAfter4kFlush <= estNoRing64,
					L"PROD-06: 4K bandRing_ flush must release stale persistent bandRing_ VRAM");
				Assert::IsTrue(bytesAfterNonCompact >= bytesAfter4kFlush &&
					(bytesAfterNonCompact - bytesAfter4kFlush) <= static_cast<uint64_t>(TdV2GpuEngine::kBandRingSlots) * static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 16u,
					L"PROD-06: compactBands toggle delta over flushed baseline must fit within non-compact bandRing_ handles (no opposite handle leak)");
			}

			// 3. F5 p1_warp_fine_down uniform |MV| > 3 px (+6.0, 0.0) with NaN at ref_clean[p] (PROD-08) + SelectP4ScratchRefSlot(0).
			{
				const int w = 96, h = 64;
				const int cw = w / 16, ch = h / 16;
				const ActiveRect full = ActiveRect::Full(w, h);
				const CellMotionField panMv = CellMotionField::Uniform(cw, ch, 6.0, 0.0, 6.0, 0.0, RegionMotionClass::Camera);

				TdV2Plane curY(w, h, 400.0), refY(w, h, 400.0);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double v = 400.0 + 28.0 * std::sin(0.35 * x) * std::cos(0.3 * y);
						curY.at(x, y) = 400.0 + 0.5 * (v - 400.0);
						refY.at(x, y) = 400.0 + 28.0 * std::sin(0.35 * (x - 6.0)) * std::cos(0.3 * y);
					}
				}
				refY.at(48, 32) = std::numeric_limits<double>::quiet_NaN(); // |MV|=6 > 3 px outside 30x31 LDS tile!

				Config cfg = MakePreset(Preset::RealTime, Mode::On);
				cfg.enableNorm16RealTimeBands = false;
				cfg.enableBandRingCache = false;
				cfg.enableBilinearHardwareWarp = true;

				FrameProcessInput ci{};
				ci.seq = 1u; ci.receivedY = curY; ci.cleanY = curY; ci.hasCleanSplit = true;
				ci.activeRect = full; ci.prevPeak = { &refY, &panMv, false };
				ci.hasStepPrior = true; ci.estimatedStepDelta = 24.0;

				StandInRegistry siCpu, siGpu;
				const FrameProcessResult cpuRes = TdV2ReferenceEngine(cfg).ProcessFrame(ci, &siCpu);

				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));
				LumaGuard gEng(ctx.gpu, cfg);
				arena.BeginFrame();
				const GpuProcessResult gpuRes = gEng.eng.ProcessFrame(ctx.gpu, ctx.dispatch, ci, &arena, &siGpu);
				Assert::IsTrue(!gpuRes.outputY.Empty() && !gpuRes.scratchShort, L"F5 |MV|>3 NaN GPU run must succeed");
				Assert::IsTrue(siCpu.IsActive(StandInKind::NonFiniteClosure) && siGpu.IsActive(StandInKind::NonFiniteClosure),
					L"PROD-08: fastUniformLds |MV|>3 NaN in ref_clean must engage NonFiniteClosure on BOTH CPU and GPU");

				double maxDiff = 0.0;
				for (size_t i = 0; i < gpuRes.outputY.v.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(gpuRes.outputY.v[i]), L"PROD-08: output must remain 100% finite");
					maxDiff = (std::max)(maxDiff, std::fabs(cpuRes.outputY.v[i] - gpuRes.outputY.v[i]));
				}
				Assert::IsTrue(maxDiff <= 1e-3, L"PROD-08: F5 |MV|>3 NaN closure must match CPU within <= 1e-3");

				// 4. SelectP4ScratchRefSlot(0) == 1 DPB Kalman slot parity.
				Assert::AreEqual(1, Detail::SelectP4ScratchRefSlot(0), L"SelectP4ScratchRefSlot(0) must pick non-aliasing slot 1");
				Assert::AreEqual(0, Detail::SelectP4ScratchRefSlot(1), L"SelectP4ScratchRefSlot(1) must pick slot 0");
			}

			ctx.AssertCleanLog();
		}
	};
} // namespace TdV2GpuWarpNs
} // namespace Tests
