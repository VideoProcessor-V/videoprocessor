// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Configurable H-Band Upper Gaussian Cutoff (`td_h_band_top_sigma`) Tests (Revision 2):
// Non-circular CPU ([Category("Cpu")]) + real D3D11 WARP GPU ([Category("GpuWarp")]) verification proving:
//   1. Exact reconstruction identity `L + M + H_td + G_top == I` (0 LSB error; <= 1e-11 floating-point tolerance),
//      non-telescoping direct 2D DoG convolution verification of `H_td` alone, empirical 2D warped-impulse oracle
//      verification of cancellation-free `FineBandBicubicWarpVarianceGain` & `BandWarpVarianceGain` all the way up to
//      `sigmaTop = 0.9999`, 0-arg `BuildBandTapsHeader()` / `BuildFineTapHeader()` function-pointer ABI compatibility,
//      and exact Parseval partition-of-unity + empirical Monte-Carlo white-noise variance transfer (Rule 1).
//   2. Top-octave white/Nyquist film grain preservation (`>= 0.98x` variance retained) when `0 < sigmaTop < kSigmaFine`
//      while mid-high codec quantization loss (`M + H_td`) recovers cleanly, paired with mandatory in-test
//      negative control proving `sigmaTop == 0.0` matches baseline bit-for-bit and attenuates top-octave grain
//      when driven by the exact same unsplit noisy input.
//   3. Multi-peak DPB Kalman `AnchorClean()` top-octave stationarity (`>= 0.99x` across 4 consecutive confirmed-peak
//      Kalman fusions, zero progressive Gaussian low-pass erosion), sub-pixel `MeasureAlignedSharpnessFromCellEnergies`
//      parity with `retainedGrainVar > 0`, and live `TdV2ReferenceEngine::SetConfig` EB / same-role history reset.
//   4. Strict schema/parser validation (`VpvSchemaKeys.h`, `TdV2::ParseTdV2Settings`, `VpvTdV2Settings`,
//      `FormatTdCtrlIStatus`, `OriginalPathway`) rejecting `< 0`, `>= kSigmaFine` (`1.0`), `NaN`, `Inf`, `'/'` ratios,
//      `"0x"` hex floats, and non-numeric tokens without mutating existing settings, plus 4-decimal Ctrl+I formatting
//      for `0 < hBandTopSigma < 0.01`.
//   5. D3D11 WARP GPU parity (`Preset::Reference` & `Preset::RealTime` with interior MAE `<= 0.05` codes), RAII VRAM
//      teardown, `0` extra dispatches when `sigmaTop > 0`, `0` VRAM / `0` dispatches under `OriginalPathway`,
//      `PrecomputeBandRingFrame` / `HasWarmBandRingFrame` warm-hit consumption + `SetConfig` invalidation,
//      `curLowBandTex` (`kPass1BandFromMemo`), `!enableSmoothLayer4Guard` (`kPass4FusedApplyGuardPart3`), and
//      multi-peak WARP GPU DPB Kalman `TD_KALMAN_DIRECT_WARP` parity against CPU.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#ifndef MAIN_SCHEMA_EXTENSION_HEADER
#define MAIN_SCHEMA_EXTENSION_HEADER "VP-V/modules/control/config/VpvStartupSchema.h"
#endif
#ifndef PROFILE_SCHEMA_EXTENSION_HEADER
#define PROFILE_SCHEMA_EXTENSION_HEADER "VP-V/modules/control/config/VpvSchemaKeys.h"
#endif

#include <RendererProfileConfig.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Settings.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Shaders.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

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
namespace TdV2HBandTopSigmaNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	namespace
	{
		constexpr double kPi = 3.14159265358979323846;

		std::wstring FmtWide(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0)
		{
			char buf[384] = {};
			std::snprintf(buf, sizeof(buf), fmt, a, b, c);
			std::wstring out;
			for (size_t i = 0; buf[i] != '\0'; ++i)
				out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(buf[i])));
			return out;
		}

		// Compute G_top = I - G(sigmaTop) strictly inside `active` using the exact U2 BandFromBase separable kernel.
		TdV2Plane ComputeTopGrainResidual(const TdV2Plane& src, const ActiveRect& active, double sigmaTop)
		{
			TdV2Plane out(src.w, src.h, 0.0);
			const double effTop = ClampHBandTopSigma(sigmaTop);
			if (!(effTop > 0.0))
				return out;
			const ActiveRect ar = active.Empty() ? ActiveRect::Full(src.w, src.h) : active.ClampedTo(src.w, src.h);
			if (ar.Empty())
				return out;
			const int aw = ar.Width();
			const int ah = ar.Height();
			std::vector<double> sub(static_cast<size_t>(aw) * static_cast<size_t>(ah), 0.0);
			for (int y = 0; y < ah; ++y)
				for (int x = 0; x < aw; ++x)
					sub[static_cast<size_t>(y) * aw + x] = src.at(ar.x0 + x, ar.y0 + y);
			const auto tapsTop = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
			std::vector<double> gTop;
			VpUnit::BandFromBase::BlurTaps(sub, gTop, aw, ah, tapsTop, VpUnit::BandFromBase::EdgeMode::Replicate);
			for (int y = 0; y < ah; ++y)
			{
				for (int x = 0; x < aw; ++x)
				{
					const size_t si = static_cast<size_t>(y) * aw + x;
					out.at(ar.x0 + x, ar.y0 + y) = sub[si] - gTop[si];
				}
			}
			return out;
		}

		// Independent direct 2D DoG oracle for H_td = G(sigmaTop) - G(kSigmaFine) inside `active` (non-telescoping check!).
		TdV2Plane ComputeDirectHTdOracle(const TdV2Plane& src, const ActiveRect& active, double sigmaTop)
		{
			TdV2Plane out(src.w, src.h, 0.0);
			const ActiveRect ar = active.Empty() ? ActiveRect::Full(src.w, src.h) : active.ClampedTo(src.w, src.h);
			if (ar.Empty())
				return out;
			const int aw = ar.Width();
			const int ah = ar.Height();
			std::vector<double> sub(static_cast<size_t>(aw) * static_cast<size_t>(ah), 0.0);
			for (int y = 0; y < ah; ++y)
				for (int x = 0; x < aw; ++x)
					sub[static_cast<size_t>(y) * aw + x] = src.at(ar.x0 + x, ar.y0 + y);
			const auto tapsFine = VpUnit::BandFromBase::Taps<double>(VpUnit::BandFromBase::kSigmaFine, 3.0, true, 0.0);
			std::vector<double> gFine;
			VpUnit::BandFromBase::BlurTaps(sub, gFine, aw, ah, tapsFine, VpUnit::BandFromBase::EdgeMode::Replicate);
			const double effTop = ClampHBandTopSigma(sigmaTop);
			std::vector<double> gTop;
			if (effTop > 0.0)
			{
				const auto tapsTop = VpUnit::BandFromBase::Taps<double>(effTop, 3.0, true, 0.0);
				VpUnit::BandFromBase::BlurTaps(sub, gTop, aw, ah, tapsTop, VpUnit::BandFromBase::EdgeMode::Replicate);
			}
			for (int y = 0; y < ah; ++y)
			{
				for (int x = 0; x < aw; ++x)
				{
					const size_t si = static_cast<size_t>(y) * aw + x;
					const double topVal = (effTop > 0.0) ? gTop[si] : sub[si];
					out.at(ar.x0 + x, ar.y0 + y) = topVal - gFine[si];
				}
			}
			return out;
		}

		// Empirical 2D spatial warped-impulse energy transfer oracle ||H_td * W(fx, fy) delta||_2^2 / ||H_td * delta||_2^2.
		double EmpiricalWarpedImpulseGain2D(double fx, double fy, double sigmaTop, bool bilinear)
		{
			const int n = 48;
			const int c = n / 2;
			double wx[4] = {};
			double wy[4] = {};
			const double px = fx - std::floor(fx);
			const double py = fy - std::floor(fy);
			if (bilinear)
			{
				wx[1] = 1.0 - px;
				wx[2] = px;
				wy[1] = 1.0 - py;
				wy[2] = py;
			}
			else
			{
				VpComposed::CubicWeights(px, wx);
				VpComposed::CubicWeights(py, wy);
			}
			TdV2Plane imp(n, n, 0.0);
			imp.at(c, c) = 1.0;
			TdV2Plane warpedImp(n, n, 0.0);
			for (int iy = 0; iy < 4; ++iy)
				for (int ix = 0; ix < 4; ++ix)
					warpedImp.at(c + (ix - 1), c + (iy - 1)) = wx[ix] * wy[iy];

			const ActiveRect full = ActiveRect::Full(n, n);
			const TdV2Plane hImp = ComputeDirectHTdOracle(imp, full, sigmaTop);
			const TdV2Plane hWarped = ComputeDirectHTdOracle(warpedImp, full, sigmaTop);
			double den = 0.0;
			double num = 0.0;
			for (size_t i = 0; i < hImp.v.size(); ++i)
			{
				den += hImp.v[i] * hImp.v[i];
				num += hWarped.v[i] * hWarped.v[i];
			}
			return (den > 0.0) ? (num / den) : 1.0;
		}

		TdV2Plane LowPassPlane(const TdV2Plane& src, double sigma)
		{
			TdV2Plane out(src.w, src.h, 0.0);
			const auto taps = VpUnit::BandFromBase::Taps<double>(sigma, 3.0, true, 0.0);
			VpUnit::BandFromBase::BlurTaps(src.v, out.v, src.w, src.h, taps, VpUnit::BandFromBase::EdgeMode::Replicate);
			return out;
		}

		double PlaneVarianceInterior(const TdV2Plane& p, int margin)
		{
			double sum = 0.0;
			double sumSq = 0.0;
			size_t n = 0;
			for (int y = margin; y + margin < p.h; ++y)
			{
				for (int x = margin; x + margin < p.w; ++x)
				{
					const double v = p.at(x, y);
					sum += v;
					sumSq += v * v;
					++n;
				}
			}
			if (n < 2)
				return 0.0;
			const double mean = sum / static_cast<double>(n);
			return (std::max)(0.0, (sumSq / static_cast<double>(n)) - mean * mean);
		}

		double PlaneMseInterior(const TdV2Plane& a, const TdV2Plane& b, int margin)
		{
			double sumSq = 0.0;
			size_t n = 0;
			for (int y = margin; y + margin < a.h; ++y)
			{
				for (int x = margin; x + margin < a.w; ++x)
				{
					const double d = a.at(x, y) - b.at(x, y);
					sumSq += d * d;
					++n;
				}
			}
			return n > 0 ? (sumSq / static_cast<double>(n)) : 0.0;
		}

		double PlaneMaeInterior(const TdV2Plane& a, const TdV2Plane& b, int margin)
		{
			double sumAbs = 0.0;
			size_t n = 0;
			for (int y = margin; y + margin < a.h; ++y)
			{
				for (int x = margin; x + margin < a.w; ++x)
				{
					sumAbs += std::fabs(a.at(x, y) - b.at(x, y));
					++n;
				}
			}
			return n > 0 ? (sumAbs / static_cast<double>(n)) : 0.0;
		}

		double MaxAbsPlaneDiff(const TdV2Plane& a, const TdV2Plane& b)
		{
			if (a.w != b.w || a.h != b.h || a.v.size() != b.v.size())
				return 1e30;
			double m = 0.0;
			for (size_t i = 0; i < a.v.size(); ++i)
				m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
			return m;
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

		pl_tex CreateFloatTex(pl_gpu gpu, int w, int h, int comps, bool sampleable, bool storable, const float* initData)
		{
			const pl_fmt_caps caps = static_cast<pl_fmt_caps>(
				(sampleable ? static_cast<int>(PL_FMT_CAP_SAMPLEABLE) : 0) |
				(storable ? static_cast<int>(PL_FMT_CAP_STORABLE) : 0));
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, comps, 32, 32, caps);
			Assert::IsNotNull(fmt, L"pl_find_fmt 32-bit float failed on WARP");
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
			Assert::IsNotNull(tex, L"pl_tex_create failed on WARP");
			return tex;
		}

		std::vector<float> PlaneToFloats(const TdV2Plane& p)
		{
			std::vector<float> v(p.v.size(), 0.0f);
			for (size_t i = 0; i < p.v.size(); ++i)
				v[i] = static_cast<float>(p.v[i]);
			return v;
		}
	}

	TEST_CLASS(TdV2HBandTopSigmaTests)
	{
	public:
		// 1. Exact reconstruction identity `L + M + H_td + G_top == I`, non-telescoping `H_td` oracle,
		//    empirical 2D warped-impulse verification up to sigmaTop = 0.9999, and 0-arg shader function-pointer ABI.
		BEGIN_TEST_METHOD_ATTRIBUTE(CpuExactOrthogonalReconstructionAndParsevalVarianceIdentity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CpuExactOrthogonalReconstructionAndParsevalVarianceIdentity)
		{
			// 0-arg shader builder function-pointer ABI check (WaveP3GpuVramKernelTests compatibility):
			{
				std::string (*pBand0)() = &TdV2::Gpu::Shaders::BuildBandTapsHeader;
				std::string (*pFine0)() = &TdV2::Gpu::Shaders::BuildFineTapHeader;
				Assert::AreEqual(TdV2::Gpu::Shaders::BuildBandTapsHeader(0.0), pBand0());
				Assert::AreEqual(TdV2::Gpu::Shaders::BuildFineTapHeader(0.0), pFine0());
				Assert::IsTrue(TdV2::Gpu::Shaders::CachedPass2MergeSolveHeader().find("td_fine_hp_warp_gain") != std::string::npos);
			}

			const int w = 96;
			const int h = 64;
			std::mt19937 rng(20261210u);
			std::normal_distribution<double> gauss(0.0, 1.0);

			TdV2Plane img(w, h, 64.0);
			const ActiveRect letterbox{ 0, 8, w, h - 8 };
			for (int y = letterbox.y0; y < letterbox.y1; ++y)
			{
				for (int x = letterbox.x0; x < letterbox.x1; ++x)
				{
					const double ramp = 200.0 + 320.0 * (static_cast<double>(x) / static_cast<double>(w));
					const double midWave = 36.0 * std::cos(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 6.0);
					const double checker = 18.0 * ((x + y) % 2 == 0 ? 1.0 : -1.0);
					const double grain = 9.0 * gauss(rng);
					img.at(x, y) = ramp + midWave + checker + grain;
				}
			}

			const double sigmas[] = { 0.0, 0.35, 0.50, 0.70, 0.85, 0.95, 0.999, 0.9999 };
			for (double sTop : sigmas)
			{
				const TdV2Plane hOracle = ComputeDirectHTdOracle(img, letterbox, sTop);
				for (int compact = 0; compact <= 1; ++compact)
				{
					const ThreeBandPlanes bands = DecomposeActiveBands(img, letterbox, nullptr, compact != 0, sTop);
					const TdV2Plane gTop = ComputeTopGrainResidual(img, letterbox, sTop);

					double maxIdentityErr = 0.0;
					double maxDirectHErr = 0.0;
					for (int y = letterbox.y0; y < letterbox.y1; ++y)
					{
						for (int x = letterbox.x0; x < letterbox.x1; ++x)
						{
							const double recon = bands.L.at(x, y) + bands.M.at(x, y) + bands.H.at(x, y) + gTop.at(x, y);
							maxIdentityErr = (std::max)(maxIdentityErr, std::fabs(recon - img.at(x, y)));
							maxDirectHErr = (std::max)(maxDirectHErr, std::fabs(bands.H.at(x, y) - hOracle.at(x, y)));
						}
					}
					Assert::IsTrue(maxIdentityErr <= 1e-11,
						FmtWide("Exact identity L+M+H_td+G_top==I violated at sigmaTop=%.4f: maxErr=%.3e",
							sTop, maxIdentityErr).c_str());
					Assert::IsTrue(maxDirectHErr <= 1e-11,
						FmtWide("Non-telescoping direct H_td DoG oracle mismatch at sigmaTop=%.4f: maxErr=%.3e",
							sTop, maxDirectHErr).c_str());
				}

				// Exact origin partition-of-unity: originLow + originMid + originFine + originTop == 1.0.
				const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains(sTop);
				const double originSum = gains.originLow + gains.originMid + gains.originFine + gains.originTop;
				Assert::IsTrue(std::fabs(originSum - 1.0) <= 1e-13,
					FmtWide("Partition of unity sum!=1 at sigmaTop=%.4f: %.15f", sTop, originSum).c_str());
				if (sTop <= 0.0)
				{
					Assert::AreEqual(0.0, gains.top, 1e-15);
					Assert::AreEqual(0.0, gains.originTop, 1e-15);
				}
				else
				{
					const BandWhiteNoiseGains baseGains = ComputeBandWhiteNoiseGains(0.0);
					Assert::IsTrue(gains.fine > 0.0 && gains.fine < baseGains.fine,
						L"Splitting H_td must strictly reduce H_td white-noise gain below unsplit fine gain");
					Assert::IsTrue(gains.top > 0.0, L"Omitted G_top white-noise gain must be positive when sigmaTop > 0");
				}

				// Exact integer-shift warp gain == 1.0 (both analytical and Lut17) even at sigmaTop = 0.9999!
				Assert::AreEqual(1.0, FineBandBicubicWarpVarianceGain(2.0, -3.0, sTop), 1e-12);
				Assert::AreEqual(1.0, BandWarpVarianceGain(2, false, 2.0, -3.0, sTop), 1e-12);
				Assert::AreEqual(1.0, BandWarpVarianceGain(2, true, 0.0, 0.0, sTop), 1e-12);
				Assert::AreEqual(0.0, ComputeSubpixelHAttenuationBias(1.0, 0.0, 0.5, 0.5, 50.0, 5.0, sTop), 1e-12);

				// Empirical 2D spatial warped-impulse verification (cancellation-free DoG check at knots & general fractions):
				const double empHalfCub = EmpiricalWarpedImpulseGain2D(0.5, 0.5, sTop, false);
				const double empHalfBil = EmpiricalWarpedImpulseGain2D(0.5, 0.5, sTop, true);
				const double empGenCub = EmpiricalWarpedImpulseGain2D(0.375, 0.25, sTop, false);
				Assert::AreEqual(empHalfCub, FineBandBicubicWarpVarianceGain(0.5, 0.5, sTop), 1e-11,
					FmtWide("Half-pel bicubic DoG warp gain mismatch vs 2D impulse oracle at sigmaTop=%.4f", sTop).c_str());
				Assert::AreEqual(empHalfCub, BandWarpVarianceGain(2, false, 0.5, 0.5, sTop), 1e-11,
					FmtWide("Lut17 half-pel bicubic DoG warp gain mismatch vs 2D impulse oracle at sigmaTop=%.4f", sTop).c_str());
				Assert::AreEqual(empHalfBil, BandWarpVarianceGain(2, true, 0.5, 0.5, sTop), 1e-11,
					FmtWide("Lut17 half-pel bilinear DoG warp gain mismatch vs 2D impulse oracle at sigmaTop=%.4f", sTop).c_str());
				Assert::AreEqual(empGenCub, FineBandBicubicWarpVarianceGain(0.375, 0.25, sTop), 1e-11,
					FmtWide("Quarter/eighth-pel bicubic DoG warp gain mismatch vs 2D impulse oracle at sigmaTop=%.4f", sTop).c_str());
			}

			// Empirical Monte-Carlo white-noise Parseval check against ComputeBandWhiteNoiseGains(0.70):
			const int nw = 192;
			const int nh = 192;
			TdV2Plane white(nw, nh, 0.0);
			for (double& v : white.v)
				v = gauss(rng);
			const double sCheck = 0.70;
			const ActiveRect full = ActiveRect::Full(nw, nh);
			const ThreeBandPlanes wb = DecomposeActiveBands(white, full, nullptr, false, sCheck);
			const TdV2Plane wTop = ComputeTopGrainResidual(white, full, sCheck);
			const BandWhiteNoiseGains gCheck = ComputeBandWhiteNoiseGains(sCheck);
			const double empFine = PlaneVarianceInterior(wb.H, 16) / PlaneVarianceInterior(white, 16);
			const double empTop = PlaneVarianceInterior(wTop, 16) / PlaneVarianceInterior(white, 16);
			Assert::IsTrue(std::fabs(empFine - gCheck.fine) < 0.015,
				FmtWide("Empirical H_td white-noise variance %.4f must match Parseval gain %.4f", empFine, gCheck.fine).c_str());
			Assert::IsTrue(std::fabs(empTop - gCheck.top) < 0.015,
				FmtWide("Empirical G_top white-noise variance %.4f must match Parseval gain %.4f", empTop, gCheck.top).c_str());
		}

		// 2. Top-octave Nyquist/fine film grain preservation (`>= 0.98x` variance) + mid-high codec detail recovery
		//    + mandatory in-test negative control (`sigmaTop = 0.0` matches baseline bit-exact and attenuates top-octave grain).
		BEGIN_TEST_METHOD_ATTRIBUTE(CpuTopOctaveGrainPreservedAtLeast098xWhileMidHighRecoversAndZeroNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CpuTopOctaveGrainPreservedAtLeast098xWhileMidHighRecoversAndZeroNegativeControl)
		{
			const int w = 96;
			const int h = 96;
			const int cw = w / kCanonicalBlockPx;
			const int ch = h / kCanonicalBlockPx;
			const ActiveRect full = ActiveRect::Full(w, h);

			TdV2Plane basePlane(w, h, 480.0);
			TdV2Plane rawDetail(w, h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					basePlane.at(x, y) = 480.0 + 70.0 * std::sin(2.0 * kPi * x / 32.0) * std::cos(2.0 * kPi * y / 32.0);
					rawDetail.at(x, y) = 30.0 * std::cos(2.0 * kPi * x / 6.4) * std::cos(2.0 * kPi * y / 6.4) +
						18.0 * std::cos(2.0 * kPi * x / 5.2) * std::sin(2.0 * kPi * y / 5.2);
				}
			}
			const TdV2Plane cleanDetail = LowPassPlane(rawDetail, 0.90);
			TdV2Plane trueScene(w, h, 480.0);
			TdV2Plane degradedBase(w, h, 480.0);
			for (size_t i = 0; i < trueScene.v.size(); ++i)
			{
				trueScene.v[i] = basePlane.v[i] + cleanDetail.v[i];
				degradedBase.v[i] = basePlane.v[i] + 0.30 * cleanDetail.v[i];
			}

			std::normal_distribution<double> gauss(0.0, 1.0);
			auto addTopOctaveFilmGrain = [&](const TdV2Plane& base, uint32_t seed) -> TdV2Plane
			{
				std::mt19937 r(seed);
				TdV2Plane env(w, h, 0.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						env.at(x, y) = 26.0 * gauss(r);
				const TdV2Plane sm = LowPassPlane(env, 1.15);
				TdV2Plane modNyq(w, h, 0.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						modNyq.at(x, y) = sm.at(x, y) * (((x + y) % 2 == 0) ? 1.0 : -1.0);
				const TdV2Plane grainOnly = ComputeTopGrainResidual(modNyq, full, 0.55);
				TdV2Plane out = base;
				for (size_t i = 0; i < base.v.size(); ++i)
					out.v[i] += grainOnly.v[i];
				return out;
			};

			const TdV2Plane curReceived = addTopOctaveFilmGrain(degradedBase, 1001u);
			const TdV2Plane prevPeakPlane = addTopOctaveFilmGrain(trueScene, 2002u);
			const TdV2Plane nextPeakPlane = addTopOctaveFilmGrain(trueScene, 3003u);

			const CellMotionField stillMotion = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			FrameProcessInput fIn{};
			fIn.seq = 1u;
			fIn.receivedY = curReceived;
			fIn.hasCleanSplit = true;
			fIn.cleanY = curReceived;
			fIn.activeRect = full;
			fIn.prevPeak.cleanPlane = &prevPeakPlane;
			fIn.prevPeak.motion = &stillMotion;
			fIn.nextPeak.cleanPlane = &nextPeakPlane;
			fIn.nextPeak.motion = &stillMotion;
			fIn.hasStepPrior = true;
			fIn.estimatedStepDelta = 16.0;
			fIn.deadZonePhi = kDeadZonePhiInter;

			Config cfgDefault = MakePreset(Preset::Reference, Mode::On);
			cfgDefault.pixelBoundKappa = 2.5;
			Config cfgExplicitZero = cfgDefault;
			cfgExplicitZero.hBandTopSigma = 0.0;

			TdV2ReferenceEngine engDefault(cfgDefault);
			TdV2ReferenceEngine engZero(cfgExplicitZero);
			const FrameProcessResult resDefault = engDefault.ProcessFrame(fIn);
			const FrameProcessResult resZero = engZero.ProcessFrame(fIn);
			Assert::AreEqual(0.0, MaxAbsPlaneDiff(resDefault.outputY, resZero.outputY), 0.0,
				L"sigmaTop=0.0 must match baseline default bit-for-bit");

			Config cfgSplit = cfgDefault;
			cfgSplit.hBandTopSigma = 0.75;
			TdV2ReferenceEngine engSplit(cfgSplit);
			const FrameProcessResult resSplit = engSplit.ProcessFrame(fIn);

			const TdV2Plane inTop = ComputeTopGrainResidual(curReceived, full, 0.55);
			const TdV2Plane outTopSplit = ComputeTopGrainResidual(resSplit.outputY, full, 0.55);
			const TdV2Plane outTopZero = ComputeTopGrainResidual(resZero.outputY, full, 0.55);

			const double inTopVar = PlaneVarianceInterior(inTop, 16);
			const double splitTopVar = PlaneVarianceInterior(outTopSplit, 16);
			const double zeroTopVar = PlaneVarianceInterior(outTopZero, 16);
			Assert::IsTrue(inTopVar > 10.0, L"Synthetic fixture must carry non-trivial top-octave film grain variance");

			const double splitRetention = splitTopVar / inTopVar;
			const double zeroRetention = zeroTopVar / inTopVar;
			Assert::IsTrue(splitRetention >= 0.98,
				FmtWide("sigmaTop=0.75 must preserve >=0.98x top-octave grain variance (got %.4fx)", splitRetention).c_str());

			const double splitTopMaxMod = MaxAbsPlaneDiff(inTop, outTopSplit);
			const double zeroTopMaxMod = MaxAbsPlaneDiff(inTop, outTopZero);
			Assert::IsTrue(zeroRetention < 0.85 && zeroTopMaxMod > 2.0,
				FmtWide("Negative control failed: sigmaTop=0.0 must modify/attenuate top-octave signal (ret=%.4f, maxMod=%.3f)",
					zeroRetention, zeroTopMaxMod).c_str());
			Assert::IsTrue(splitTopMaxMod < 0.25 * zeroTopMaxMod,
				FmtWide("sigmaTop=0.75 must leave top-octave signal dramatically less touched than sigmaTop=0.0 (%.4f vs %.4f)",
					splitTopMaxMod, zeroTopMaxMod).c_str());

			auto extractStructureBelowTop = [&](const TdV2Plane& p) -> TdV2Plane
			{
				const ThreeBandPlanes b = DecomposeActiveBands(p, full, nullptr, false, 0.75);
				TdV2Plane s(w, h, 0.0);
				for (size_t i = 0; i < s.v.size(); ++i)
					s.v[i] = b.L.v[i] + b.M.v[i] + b.H.v[i];
				return s;
			};
			const TdV2Plane trueStruct = extractStructureBelowTop(trueScene);
			const TdV2Plane inStruct = extractStructureBelowTop(curReceived);
			const TdV2Plane outStruct = extractStructureBelowTop(resSplit.outputY);
			const double mseBefore = PlaneMseInterior(inStruct, trueStruct, 16);
			const double mseAfter = PlaneMseInterior(outStruct, trueStruct, 16);
			Assert::IsTrue(mseAfter < 0.55 * mseBefore,
				FmtWide("Mid-high codec loss (L+M+H_td) must recover cleanly with sigmaTop=0.75 (mseBefore=%.3f -> mseAfter=%.3f)",
					mseBefore, mseAfter).c_str());
		}

		// 3. Multi-peak DPB Kalman top-octave anchor stationarity (F-03), sub-pixel alignedSharpness with
		//    retainedGrainVar > 0 (F-04), and live SetConfig EB / same-role history reset (F-09).
		BEGIN_TEST_METHOD_ATTRIBUTE(CpuMultiPeakDpbKalmanPreservesTopOctaveAnchorStationarityAndSubpixelSharpnessParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CpuMultiPeakDpbKalmanPreservesTopOctaveAnchorStationarityAndSubpixelSharpnessParity)
		{
			const int w = 64;
			const int h = 64;
			const int cw = w / kCanonicalBlockPx;
			const int ch = h / kCanonicalBlockPx;
			const size_t numCells = static_cast<size_t>(cw) * static_cast<size_t>(ch);
			const ActiveRect full = ActiveRect::Full(w, h);
			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			// (A) Stationary scene containing fine Nyquist micro-texture (G_top) across 4 confirmed peaks with DPB Kalman enabled:
			TdV2Plane scene(w, h, 500.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double lowMid = 45.0 * std::sin(2.0 * kPi * x / 16.0) + 22.0 * std::cos(2.0 * kPi * y / 6.0);
					const double micro = 16.0 * (((x + y) % 2 == 0) ? 1.0 : -1.0);
					scene.at(x, y) = 500.0 + lowMid + micro;
				}
			}
			// Slightly distinct prevPeak / nextPeak realizations so anchorClean_ does not bitwise-duplicate prevPeak:
			TdV2Plane prevRef = scene;
			TdV2Plane nextRef = scene;
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					prevRef.at(x, y) += 0.25 * std::sin(2.0 * kPi * (x + y) / 11.0);
					nextRef.at(x, y) -= 0.25 * std::sin(2.0 * kPi * (x + y) / 11.0);
				}
			}

			Config cfgKalman = MakePreset(Preset::Reference, Mode::On);
			cfgKalman.enableAnchoredCarry = true;
			cfgKalman.enableDpbDetailBankV2 = true;
			cfgKalman.enableDpbKalmanAccum = true;
			cfgKalman.hBandTopSigma = 0.75;
			cfgKalman.pixelBoundKappa = 2.5;

			TdV2ReferenceEngine engKal(cfgKalman);
			double initialAnchorTopVar = 0.0;
			size_t totalKalmanCells = 0;

			// Sequence: Peak1 (seq=1) -> Inter (seq=2) -> Peak2 (seq=3) -> Inter (seq=4) -> Peak3 (seq=5) -> Inter (seq=6) -> Peak4 (seq=7)
			for (int step = 1; step <= 7; ++step)
			{
				const bool isPeak = (step % 2 == 1);
				FrameProcessInput in{};
				in.seq = static_cast<uint64_t>(step);
				in.receivedY = scene;
				in.hasCleanSplit = true;
				in.cleanY = scene;
				in.activeRect = full;
				in.prevPeak.cleanPlane = &prevRef;
				in.prevPeak.motion = &stillMf;
				in.nextPeak.cleanPlane = &nextRef;
				in.nextPeak.motion = &stillMf;
				in.hasCarryMotion = true;
				in.carryMotion = stillMf;
				in.isConfirmedPeak = isPeak;
				in.hasAnchorComposedMotion = true;
				in.anchorComposedMotion = stillMf;
				in.hasStepPrior = true;
				in.estimatedStepDelta = 8.0;
				in.deadZonePhi = kDeadZonePhiInter;

				const FrameProcessResult r = engKal.ProcessFrame(in);
				Assert::IsTrue(engKal.HasAnchor(), L"Confirmed peak sequence must maintain active DPB anchor");
				if (step == 1)
				{
					initialAnchorTopVar = PlaneVarianceInterior(ComputeTopGrainResidual(engKal.AnchorClean(), full, 0.55), 8);
					Assert::IsTrue(initialAnchorTopVar > 50.0, L"Initial anchor must contain strong stationary top-octave micro-texture");
				}
				else if (isPeak)
				{
					Assert::IsTrue(r.anchoredCarryUsed, L"Subsequent confirmed peaks must bind anchoredCarryRefIdx");
					Assert::IsTrue(r.dpbKalmanUpdatedCells > 0, L"Confirmed peaks 2..4 must execute DPB Kalman precision fusion");
					totalKalmanCells += r.dpbKalmanUpdatedCells;
				}
			}
			Assert::AreEqual(3u * numCells, totalKalmanCells, L"All cells across peaks 2..4 must fuse via DPB Kalman");
			const double finalAnchorTopVar = PlaneVarianceInterior(ComputeTopGrainResidual(engKal.AnchorClean(), full, 0.55), 8);
			const double anchorTopRetention = finalAnchorTopVar / initialAnchorTopVar;
			Assert::IsTrue(anchorTopRetention >= 0.99,
				FmtWide("DPB Kalman AnchorClean must NOT suffer Gaussian erosion of G_top across 4 peaks (retention=%.4f)",
					anchorTopRetention).c_str());

			// (B) Sub-pixel motion + retainedGrainVar > 0 alignedSharpness parity with MeasureAlignedSharpnessFromCellEnergies(..., effTopSigma):
			{
				const CellMotionField halfPelMf = CellMotionField::Uniform(cw, ch, 0.5, 0.5, 0.5, 0.5, RegionMotionClass::Camera);
				TdV2Plane prevShifted(w, h, 500.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						prevShifted.at(x, y) = 500.0 + 38.0 * std::cos(2.0 * kPi * (x - 0.5) / 5.5) * std::cos(2.0 * kPi * (y - 0.5) / 5.5);
				TdV2Plane curSharp(w, h, 500.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						curSharp.at(x, y) = 500.0 + 38.0 * std::cos(2.0 * kPi * x / 5.5) * std::cos(2.0 * kPi * y / 5.5);

				FrameProcessInput sIn{};
				sIn.seq = 100u;
				sIn.receivedY = curSharp;
				sIn.hasCleanSplit = true;
				sIn.cleanY = curSharp;
				sIn.activeRect = full;
				sIn.prevPeak.cleanPlane = &prevShifted;
				sIn.prevPeak.motion = &halfPelMf;
				sIn.retainedGrainVar.assign(numCells, 24.0);
				sIn.hasStepPrior = true;
				sIn.estimatedStepDelta = 10.0;

				Config cfgSh0 = MakePreset(Preset::Reference, Mode::On);
				cfgSh0.hBandTopSigma = 0.0;
				Config cfgShTop = cfgSh0;
				cfgShTop.hBandTopSigma = 0.85;

				TdV2ReferenceEngine e0(cfgSh0);
				TdV2ReferenceEngine eTop(cfgShTop);
				const FrameProcessResult r0 = e0.ProcessFrame(sIn);
				const FrameProcessResult rTop = eTop.ProcessFrame(sIn);
				Assert::IsTrue(r0.alignedSharpness.valid && rTop.alignedSharpness.valid);
				// Verify directly that passing effTopSigma changes the sub-pixel grain-subtracted sharpness estimate vs unsplit 0.0:
				Assert::IsTrue(std::fabs(rTop.alignedSharpness.relativeSharpnessR - r0.alignedSharpness.relativeSharpnessR) > 1e-4,
					L"Sub-pixel alignedSharpness with retainedGrainVar>0 must account for effTopSigma H_td transfer & warp gain");
			}

			// (C) Live SetConfig(hBandTopSigma) resets a2eHistory_ / a2eHistoryPerRef_ / sameRoleStats_ cleanly:
			{
				Config cWarm0 = MakePreset(Preset::Reference, Mode::On);
				cWarm0.enableTwoFrameSameRoleStatsPool = true;
				cWarm0.hBandTopSigma = 0.0;
				Config cTargetTop = cWarm0;
				cTargetTop.hBandTopSigma = 0.80;

				TdV2ReferenceEngine warmedEng(cWarm0);
				for (uint64_t f = 1; f <= 3; ++f)
				{
					FrameProcessInput wIn{};
					wIn.seq = f;
					wIn.receivedY = prevRef;
					wIn.hasCleanSplit = true;
					wIn.cleanY = prevRef;
					wIn.activeRect = full;
					wIn.prevPeak.cleanPlane = &scene;
					wIn.prevPeak.motion = &stillMf;
					wIn.nextPeak.cleanPlane = &nextRef;
					wIn.nextPeak.motion = &stillMf;
					wIn.frameRole = QualityPattern::FrameRole::NonReference;
					warmedEng.ProcessFrame(wIn);
				}

				warmedEng.ResetCarry();
				warmedEng.SetConfig(cTargetTop);

				TdV2ReferenceEngine freshEng(cTargetTop);
				FrameProcessInput testIn{};
				testIn.seq = 50u;
				testIn.isCutOrSpanInvalid = false;
				testIn.receivedY = prevRef;
				testIn.hasCleanSplit = true;
				testIn.cleanY = prevRef;
				testIn.activeRect = full;
				testIn.prevPeak.cleanPlane = &scene;
				testIn.prevPeak.motion = &stillMf;
				testIn.nextPeak.cleanPlane = &nextRef;
				testIn.nextPeak.motion = &stillMf;
				testIn.frameRole = QualityPattern::FrameRole::NonReference;

				// Sync seq continuity so neither triggers sequence-gap reset — only SetConfig's history reset!
				FrameProcessInput probeWarm = testIn;
				probeWarm.seq = 4u;
				FrameProcessInput probeFresh = testIn;
				probeFresh.seq = 4u;
				const FrameProcessResult outWarmed = warmedEng.ProcessFrame(probeWarm);
				const FrameProcessResult outFresh = freshEng.ProcessFrame(probeFresh);
				Assert::AreEqual(0.0, MaxAbsPlaneDiff(outWarmed.outputY, outFresh.outputY), 1e-12,
					L"SetConfig changing hBandTopSigma must flush stale unsplit EB/same-role history");
			}
		}

		// 4. Schema, runtime parser, VpvTdV2Settings, OriginalPathway, and Ctrl+I visibility verification.
		BEGIN_TEST_METHOD_ATTRIBUTE(CpuSchemaValidationRejectsOutOfRangeAndWiresCtrlIAndOriginalPathway)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CpuSchemaValidationRejectsOutOfRangeAndWiresCtrlIAndOriginalPathway)
		{
			using Verdict = RendererProfileConfig::ProfileSchemaHooks::Verdict;

			const char* validTokens[] = { "0", "0.0", "0.004", "0.25", "0.35", "0.50", "0.70", "0.85", "0.999" };
			for (const char* tok : validTokens)
			{
				Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "td_h_band_top_sigma", tok) == Verdict::Valid,
					L"VpvSchemaKeys must accept valid td_h_band_top_sigma in [0.0, 1.0)");
				TdV2RuntimeSettings s;
				std::string problem;
				Assert::IsTrue(ParseTdV2Settings("td_h_band_top_sigma", tok, s, problem),
					L"ParseTdV2Settings must accept valid td_h_band_top_sigma in [0.0, 1.0)");
				Assert::IsTrue(problem.empty());
			}

			// Out-of-range (< 0 or >= kSigmaFine == 1.0), ratio ('1/2'), hex-float ('0x1p-2'), and malformed tokens
			// MUST be rejected identically by BOTH schema and parser!
			const char* invalidTokens[] = {
				"-0.001", "-1.0", "1.0", "1.00", "1.0001", "2.5", "nan", "inf", "-inf",
				"", "off", "on", "auto", "0.5px", "1/2", "0/1", "0x1p-2", "0X0.5p0"
			};
			for (const char* bad : invalidTokens)
			{
				Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "td_h_band_top_sigma", bad) == Verdict::Invalid,
					L"VpvSchemaKeys must reject out-of-range, ratio, hex-float, or malformed td_h_band_top_sigma");
				TdV2RuntimeSettings s;
				s.hBandTopSigma = 0.55;
				std::string problem;
				Assert::IsFalse(ParseTdV2Settings("td_h_band_top_sigma", bad, s, problem),
					L"ParseTdV2Settings must reject out-of-range, ratio, hex-float, or malformed td_h_band_top_sigma");
				Assert::AreEqual(0.55, s.hBandTopSigma, 0.0, L"Rejected parse must leave existing hBandTopSigma untouched");
				Assert::IsFalse(problem.empty(), L"Rejected parse must populate diagnostic message");
			}

			// VpvTdV2Settings::Assign + ValueOf + ToTdV2Config + OriginalPathway override + Ctrl+I visibility:
			VpvRenderer::Fields fields{};
			const auto* ref = VpvTdV2Settings::Find("td_h_band_top_sigma");
			Assert::IsNotNull(ref, L"td_h_band_top_sigma must be registered in VpvTdV2Settings::Fields");
			std::string prob;
			Assert::IsTrue(VpvTdV2Settings::Assign(fields, *ref, "0.70", prob));
			Assert::AreEqual(0.70, fields.tdHBandTopSigma, 1e-12);
			{
				const std::string serialized = VpvTdV2Settings::ValueOf(fields, *ref);
				VpvRenderer::Fields roundTrip{};
				std::string rtProb;
				Assert::IsTrue(VpvTdV2Settings::Assign(roundTrip, *ref, serialized, rtProb),
					L"VpvTdV2Settings::ValueOf output must round-trip cleanly through Assign");
				Assert::AreEqual(fields.tdHBandTopSigma, roundTrip.tdHBandTopSigma, 0.0,
					L"VpvTdV2Settings::ValueOf 17-digit serialization must preserve exact IEEE-754 double (0 ULP)");
			}
			Assert::IsFalse(VpvTdV2Settings::Assign(fields, *ref, "1/2", prob));
			Assert::IsFalse(VpvTdV2Settings::Assign(fields, *ref, "1.0", prob));
			Assert::AreEqual(0.70, fields.tdHBandTopSigma, 1e-12, L"Invalid Assign must not clobber fields.tdHBandTopSigma");

			fields.temporalDetail = "on";
			const Config liveCfg = VpvTdV2Settings::ToTdV2Config(fields, /*originalPathway=*/false);
			Assert::AreEqual(0.70, liveCfg.hBandTopSigma, 1e-12);
			Assert::IsTrue(liveCfg.IsEnabled());

			const Config origCfg = VpvTdV2Settings::ToTdV2Config(fields, /*originalPathway=*/true);
			Assert::IsFalse(origCfg.IsEnabled(), L"OriginalPathway must force TD Mode::Off");

			TdCtrlIStatusInput ctrlIn{};
			ctrlIn.settings = VpvTdV2Settings::ToTdV2RuntimeSettings(fields);
			ctrlIn.wiredToLiveRenderer = true;
			ctrlIn.picturePassConnected = true;
			const std::string activeStatus = FormatTdCtrlIStatus(ctrlIn);
			Assert::IsTrue(activeStatus.find("h_top_sigma=0.70") != std::string::npos,
				L"FormatTdCtrlIStatus must visibly report h_top_sigma=0.70 whenever active");

			// Sub-0.01 active value must print with 4-decimal precision rather than misleadingly formatting as 0.00!
			ctrlIn.settings.hBandTopSigma = 0.004;
			const std::string tinyActiveStatus = FormatTdCtrlIStatus(ctrlIn);
			Assert::IsTrue(tinyActiveStatus.find("h_top_sigma=0.0040") != std::string::npos,
				L"FormatTdCtrlIStatus must report sub-0.01 active hBandTopSigma with 4 decimals (0.0040, never 0.00)");

			ctrlIn.settings.hBandTopSigma = 0.0;
			const std::string defaultStatus = FormatTdCtrlIStatus(ctrlIn);
			Assert::IsTrue(defaultStatus.find("h_top_sigma=") == std::string::npos,
				L"Negative control: FormatTdCtrlIStatus must omit h_top_sigma when disabled at 0.0");
		}

		// 5. Real D3D11 WARP GPU parity with CPU reference (`Preset::Reference` & `Preset::RealTime`),
		//    RAII VRAM cleanup, 0 extra dispatches when `sigmaTop > 0`, 0 VRAM / 0 dispatches on `OriginalPathway`,
		//    `PrecomputeBandRingFrame` / `HasWarmBandRingFrame` + `SetConfig` invalidation, `curLowBandTex` memo,
		//    `!enableSmoothLayer4Guard`, and multi-peak WARP GPU DPB Kalman `TD_KALMAN_DIRECT_WARP` parity.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpMatchesCpuPreservesTopOctaveGrainAndHonorsZeroExtraWorkAndOriginalPathway)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpMatchesCpuPreservesTopOctaveGrainAndHonorsZeroExtraWorkAndOriginalPathway)
		{
			WarpContext wc;
			wc.AssertReady();
			const int w = 64;
			const int h = 64;
			const int cw = w / kCanonicalBlockPx;
			const int ch = h / kCanonicalBlockPx;
			const ActiveRect full = ActiveRect::Full(w, h);

			std::normal_distribution<double> gauss(0.0, 1.0);

			TdV2Plane basePlane(w, h, 480.0);
			TdV2Plane rawDetail(w, h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					basePlane.at(x, y) = 480.0 + 70.0 * std::sin(2.0 * kPi * x / 32.0) * std::cos(2.0 * kPi * y / 32.0);
					rawDetail.at(x, y) = 30.0 * std::cos(2.0 * kPi * x / 6.4) * std::cos(2.0 * kPi * y / 6.4) +
						18.0 * std::cos(2.0 * kPi * x / 5.2) * std::sin(2.0 * kPi * y / 5.2);
				}
			}
			const TdV2Plane cleanDetail = LowPassPlane(rawDetail, 0.90);
			TdV2Plane trueScene(w, h, 480.0);
			TdV2Plane degraded(w, h, 480.0);
			for (size_t i = 0; i < trueScene.v.size(); ++i)
			{
				trueScene.v[i] = basePlane.v[i] + cleanDetail.v[i];
				degraded.v[i] = basePlane.v[i] + 0.30 * cleanDetail.v[i];
			}

			auto withTopGrain = [&](const TdV2Plane& base, uint32_t seed) -> TdV2Plane
			{
				std::mt19937 r(seed);
				TdV2Plane env(w, h, 0.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						env.at(x, y) = 26.0 * gauss(r);
				const TdV2Plane sm = LowPassPlane(env, 1.15);
				TdV2Plane modNyq(w, h, 0.0);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						modNyq.at(x, y) = sm.at(x, y) * (((x + y) % 2 == 0) ? 1.0 : -1.0);
				const TdV2Plane topOnly = ComputeTopGrainResidual(modNyq, full, 0.55);
				TdV2Plane out = base;
				for (size_t i = 0; i < out.v.size(); ++i)
					out.v[i] += topOnly.v[i];
				return out;
			};

			const TdV2Plane curRec = withTopGrain(degraded, 1001u);
			const TdV2Plane prevRef = withTopGrain(trueScene, 2002u);
			const TdV2Plane nextRef = withTopGrain(trueScene, 3003u);
			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			FrameProcessInput fIn{};
			fIn.seq = 10u;
			fIn.receivedY = curRec;
			fIn.hasCleanSplit = true;
			fIn.cleanY = curRec;
			fIn.activeRect = full;
			fIn.prevPeak.cleanPlane = &prevRef;
			fIn.prevPeak.motion = &stillMf;
			fIn.nextPeak.cleanPlane = &nextRef;
			fIn.nextPeak.motion = &stillMf;
			fIn.hasStepPrior = true;
			fIn.estimatedStepDelta = 16.0;
			fIn.deadZonePhi = kDeadZonePhiInter;

			{
				VpvRenderer::Fields origFields{};
				origFields.temporalDetail = "on";
				origFields.tdHBandTopSigma = 0.75;
				const Config origCfg = VpvTdV2Settings::ToTdV2Config(origFields, /*originalPathway=*/true);
				LumaGpuGuard origGpu(wc.gpu, origCfg);
				const GpuProcessResult origRes = origGpu.engine.ProcessFrame(wc.gpu, wc.dispatch, fIn, nullptr);
				Assert::IsTrue(origRes.succeeded);
				Assert::AreEqual(0, origRes.dispatchCount, L"OriginalPathway must issue 0 GPU dispatches");
				Assert::AreEqual(static_cast<uint64_t>(0u), origGpu.engine.AllocatedPersistentVramBytes(),
					L"OriginalPathway must allocate 0 B of persistent GPU VRAM");
				Assert::AreEqual(0.0, MaxAbsPlaneDiff(curRec, origRes.outputY), 0.0);
			}

			for (Preset preset : { Preset::Reference, Preset::RealTime })
			{
				Config cfg0 = MakePreset(preset, Mode::On);
				if (preset == Preset::RealTime)
					ApplyRealTime4k60Speedups(cfg0);
				cfg0.pixelBoundKappa = 2.5;
				cfg0.hBandTopSigma = 0.0;

				Config cfgTop = cfg0;
				cfgTop.hBandTopSigma = 0.75;

				TdV2ReferenceEngine cpu0(cfg0);
				TdV2ReferenceEngine cpuTop(cfgTop);
				const FrameProcessResult cRes0 = cpu0.ProcessFrame(fIn);
				const FrameProcessResult cResTop = cpuTop.ProcessFrame(fIn);

				VpSkeleton::PlTexBackend backend(wc.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena0(backend);
				Assert::IsTrue(arena0.Reserve(VpSkeleton::PlanArena(TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfg0), VpSkeleton::Tier::T1)));
				arena0.BeginFrame();

				LumaGpuGuard gpuGuard(wc.gpu, cfg0);
				TdV2GpuEngine& gpuEng = gpuGuard.engine;
				const GpuProcessResult gRes0 = gpuEng.ProcessFrame(wc.gpu, wc.dispatch, fIn, &arena0);
				Assert::IsTrue(gRes0.succeeded, L"GPU ProcessFrame (sigmaTop=0.0) must succeed");

				gpuEng.ResetCarry(wc.gpu);
				gpuEng.SetConfig(cfgTop);
				arena0.BeginFrame();
				const GpuProcessResult gResTop = gpuEng.ProcessFrame(wc.gpu, wc.dispatch, fIn, &arena0);
				Assert::IsTrue(gResTop.succeeded, L"GPU ProcessFrame (sigmaTop=0.75) must succeed");
				Assert::AreEqual(gRes0.dispatchCount, gResTop.dispatchCount,
					L"Fused H_td decomposition + Layer-4 guard must use 0 extra GPU passes");

				const double maxTol = (preset == Preset::Reference) ? 1e-3 : 0.35;
				const double maeTol = (preset == Preset::Reference) ? 2e-4 : 0.05;
				const double diff0 = MaxAbsPlaneDiff(cRes0.outputY, gRes0.outputY);
				const double diffTop = MaxAbsPlaneDiff(cResTop.outputY, gResTop.outputY);
				const double maeTop = PlaneMaeInterior(cResTop.outputY, gResTop.outputY, 8);
				Assert::IsTrue(diff0 <= maxTol,
					FmtWide("GPU vs CPU parity failed at sigmaTop=0.0: maxDiff=%.6f (tol=%.4f)", diff0, maxTol).c_str());
				Assert::IsTrue(diffTop <= maxTol && maeTop <= maeTol,
					FmtWide("GPU vs CPU parity failed at sigmaTop=0.75: maxDiff=%.6f, mae=%.6f", diffTop, maeTop).c_str());

				const double inTopVar = PlaneVarianceInterior(ComputeTopGrainResidual(curRec, full, 0.55), 12);
				const double gpuTopVarSplit = PlaneVarianceInterior(ComputeTopGrainResidual(gResTop.outputY, full, 0.55), 12);
				const double gpuTopVarZero = PlaneVarianceInterior(ComputeTopGrainResidual(gRes0.outputY, full, 0.55), 12);
				Assert::IsTrue((gpuTopVarSplit / inTopVar) >= 0.98,
					FmtWide("GPU output must preserve >=0.98x top-octave variance at sigmaTop=0.75 (got %.4fx)",
						gpuTopVarSplit / inTopVar).c_str());
				Assert::IsTrue((gpuTopVarZero / inTopVar) < 0.85,
					FmtWide("GPU negative control sigmaTop=0.0 must attenuate top-octave variance (got %.4fx)",
						gpuTopVarZero / inTopVar).c_str());
			}

			// Exercise !enableSmoothLayer4Guard (kPass4FusedApplyGuardPart3 with TD_HAS_TOP_SIGMA=1),
			// curLowBandTex memo (kPass1BandFromMemo with TD_HAS_TOP_SIGMA=1), and PrecomputeBandRingFrame + SetConfig invalidation:
			{
				Config cfgMemo = MakePreset(Preset::Reference, Mode::On);
				cfgMemo.hBandTopSigma = 0.75;
				cfgMemo.enableSmoothLayer4Guard = false;
				cfgMemo.enableBandRingCache = true;
				cfgMemo.sourceBits = 10;

				VpSkeleton::PlTexBackend backend(wc.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfgMemo), VpSkeleton::Tier::T1)));

				const TdV2Plane lowMemoPlane = LowPassPlane(curRec, VpUnit::BandFromBase::kSigmaBase);
				const std::vector<float> curF = PlaneToFloats(curRec);
				const std::vector<float> prevF = PlaneToFloats(prevRef);
				const std::vector<float> nextF = PlaneToFloats(nextRef);
				const std::vector<float> lowMemoF = PlaneToFloats(lowMemoPlane);

				OwnedTex tCur(wc.gpu), tPrev(wc.gpu), tNext(wc.gpu), tMemo(wc.gpu), tOut(wc.gpu);
				tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, curF.data());
				tPrev.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, prevF.data());
				tNext.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, nextF.data());
				tMemo.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, lowMemoF.data());
				tOut.tex = CreateFloatTex(wc.gpu, w, h, 1, true, true, nullptr);

				LumaGpuGuard gGuard(wc.gpu, cfgMemo);
				arena.BeginFrame();
				Assert::IsTrue(gGuard.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 201u, tPrev.tex, full, 10, &arena));
				Assert::IsTrue(gGuard.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 203u, tNext.tex, full, 10, &arena));
				Assert::IsTrue(gGuard.engine.HasWarmBandRingFrame(201u, tPrev.tex, 10, full));
				Assert::IsTrue(gGuard.engine.HasWarmBandRingFrame(203u, tNext.tex, 10, full));

				GpuFrameInput gIn{};
				gIn.seq = 202u;
				gIn.w = w;
				gIn.h = h;
				gIn.activeRect = full;
				gIn.receivedYTex = tCur.tex;
				gIn.cleanYTex = tCur.tex;
				gIn.hasCleanSplit = true;
				gIn.curLowBandTex = tMemo.tex;
				gIn.prevPeak.cleanTex = tPrev.tex;
				gIn.prevPeak.cleanSeq = 201u;
				gIn.prevPeak.motion = &stillMf;
				gIn.nextPeak.cleanTex = tNext.tex;
				gIn.nextPeak.cleanSeq = 203u;
				gIn.nextPeak.motion = &stillMf;
				gIn.hasStepPrior = true;
				gIn.estimatedStepDelta = 16.0;
				gIn.deadZonePhi = kDeadZonePhiInter;

				GpuFrameOutput gOut{};
				gOut.outputYTex = tOut.tex;
				gOut.readbackCellDiagnostics = true;

				arena.BeginFrame();
				Assert::IsTrue(gGuard.engine.ProcessFrameGpu(wc.gpu, wc.dispatch, gIn, gOut, &arena));
				Assert::IsTrue(gOut.succeeded && gOut.usedExternalBandMemo,
					L"kPass1BandFromMemo with TD_HAS_TOP_SIGMA=1 must succeed and consume curLowBandTex");
				Assert::IsTrue(gOut.bandRingHits >= 2u,
					L"Prewarmed bandRing_ slots must hit during ProcessFrameGpu at matching hBandTopSigma");

				TdV2Plane gpuOutPlane;
				Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOut.tex, w, h, gpuOutPlane));
				TdV2ReferenceEngine cpuMemo(cfgMemo);
				const FrameProcessResult cpuMemoRes = cpuMemo.ProcessFrame(fIn);
				Assert::IsTrue(MaxAbsPlaneDiff(cpuMemoRes.outputY, gpuOutPlane) <= 2e-3,
					L"GPU kPass1BandFromMemo + !enableSmoothLayer4Guard + warm bandRing_ must match CPU Reference");

				// Live SetConfig change of hBandTopSigma MUST invalidate warm bandRing_ slots immediately!
				Config cfgDifferentTop = cfgMemo;
				cfgDifferentTop.hBandTopSigma = 0.50;
				gGuard.engine.SetConfig(cfgDifferentTop);
				Assert::IsFalse(gGuard.engine.HasWarmBandRingFrame(201u, tPrev.tex, 10, full),
					L"Changing hBandTopSigma must flush warm bandRing_ slots decomposed under old cutoff");
			}

			// Multi-peak WARP GPU DPB Kalman parity (TD_KALMAN_DIRECT_WARP=1 in kPassDpbKalmanUpdate):
			{
				Config cfgKal = MakePreset(Preset::Reference, Mode::On);
				cfgKal.enableAnchoredCarry = true;
				cfgKal.enableDpbDetailBankV2 = true;
				cfgKal.enableDpbKalmanAccum = true;
				cfgKal.hBandTopSigma = 0.75;
				cfgKal.pixelBoundKappa = 2.5;

				TdV2Plane stationaryScene = trueScene;
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
						stationaryScene.at(x, y) += 14.0 * (((x + y) % 2 == 0) ? 1.0 : -1.0);
				TdV2Plane pRef = stationaryScene;
				TdV2Plane nRef = stationaryScene;
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						pRef.at(x, y) += 0.25 * std::sin(2.0 * kPi * (x + y) / 11.0);
						nRef.at(x, y) -= 0.25 * std::sin(2.0 * kPi * (x + y) / 11.0);
					}
				}

				VpSkeleton::PlTexBackend backend(wc.gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfgKal), VpSkeleton::Tier::T1)));

				TdV2ReferenceEngine cpuKal(cfgKal);
				LumaGpuGuard gpuKal(wc.gpu, cfgKal);
				size_t gpuKalmanUpdates = 0;
				for (int step = 1; step <= 5; ++step)
				{
					const bool isPeak = (step % 2 == 1);
					FrameProcessInput kIn{};
					kIn.seq = static_cast<uint64_t>(step);
					kIn.receivedY = stationaryScene;
					kIn.hasCleanSplit = true;
					kIn.cleanY = stationaryScene;
					kIn.activeRect = full;
					kIn.prevPeak.cleanPlane = &pRef;
					kIn.prevPeak.motion = &stillMf;
					kIn.nextPeak.cleanPlane = &nRef;
					kIn.nextPeak.motion = &stillMf;
					kIn.hasCarryMotion = true;
					kIn.carryMotion = stillMf;
					kIn.isConfirmedPeak = isPeak;
					kIn.hasAnchorComposedMotion = true;
					kIn.anchorComposedMotion = stillMf;
					kIn.hasStepPrior = true;
					kIn.estimatedStepDelta = 8.0;
					kIn.deadZonePhi = kDeadZonePhiInter;

					const FrameProcessResult cR = cpuKal.ProcessFrame(kIn);
					arena.BeginFrame();
					const GpuProcessResult gR = gpuKal.engine.ProcessFrame(wc.gpu, wc.dispatch, kIn, &arena);
					Assert::IsTrue(gR.succeeded, L"WARP GPU DPB Kalman ProcessFrame must succeed");
					if (step > 1 && isPeak)
						gpuKalmanUpdates += gR.dpbKalmanUpdatedCells;
					Assert::IsTrue(MaxAbsPlaneDiff(cR.outputY, gR.outputY) <= 5e-3,
						FmtWide("WARP GPU vs CPU DPB Kalman output mismatch at step %0.f: maxDiff=%.6f",
							static_cast<double>(step), MaxAbsPlaneDiff(cR.outputY, gR.outputY)).c_str());
				}
				Assert::IsTrue(gpuKalmanUpdates > 0, L"WARP GPU must execute kPassDpbKalmanUpdate with TD_KALMAN_DIRECT_WARP=1");
			}
			wc.AssertCleanLog("GpuWarpMatchesCpuPreservesTopOctaveGrainAndHonorsZeroExtraWorkAndOriginalPathway");
		}

  BEGIN_TEST_METHOD_ATTRIBUTE(P106CpuReducedSimplexConvexSolverHighBitDepthAndRankDeficientParity)
   TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
  END_TEST_METHOD_ATTRIBUTE()
  TEST_METHOD(P106CpuReducedSimplexConvexSolverHighBitDepthAndRankDeficientParity)
  {
   const double C16[kMaxBlendRefs][kMaxBlendRefs] = {
    { 4.0e9, 1.0e9, 0.0, 0.0 }, { 1.0e9, 4.0e9, 0.0, 0.0 }, { 0.0, 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0, 0.0 } };
   const double c16[kMaxBlendRefs] = { 3.5e9, 3.5e9, 0.0, 0.0 };
   const BlendSolveResult r16 = SolveConvexWeights(C16, c16, 2, 1e-4);
   Assert::IsFalse(r16.singular || r16.nonFiniteClosed);
   Assert::AreEqual(0.5, r16.weights[0], 1e-9, L"P1-06: 16-bit HDR simplex boundary w0=0.5");
   Assert::AreEqual(0.5, r16.weights[1], 1e-9, L"P1-06: 16-bit HDR simplex boundary w1=0.5");

   std::mt19937_64 rng(20261213ULL);
   std::uniform_real_distribution<double> u01(0.0, 1.0);
   std::normal_distribution<double> gn(0.0, 1.0);
   int boundaryCount = 0, interiorCount = 0;
   for (int trial = 0; trial < 256; ++trial)
   {
    const int K = 1 + (trial % kMaxBlendRefs);
    const double scale = std::pow(10.0, -1.0 + 10.6 * u01(rng));
    double C[kMaxBlendRefs][kMaxBlendRefs] = {}, c[kMaxBlendRefs] = {};
    if (trial % 4 == 0)
    {
     double v[kMaxBlendRefs] = {};
     for (int i = 0; i < K; ++i) v[i] = gn(rng);
     for (int i = 0; i < K; ++i)
      for (int j = 0; j < K; ++j) C[i][j] = scale * v[i] * v[j];
    }
    else
    {
     for (int r = 0; r < K + 2; ++r)
     {
      double row[kMaxBlendRefs] = {};
      for (int i = 0; i < K; ++i) row[i] = gn(rng);
      for (int i = 0; i < K; ++i)
       for (int j = 0; j < K; ++j) C[i][j] += scale * row[i] * row[j];
     }
    }
    const double cMult = (trial % 2 == 0) ? 2.2 : 0.35;
    for (int i = 0; i < K; ++i) c[i] = scale * cMult * (0.5 + gn(rng));
    const BlendSolveResult r = SolveConvexWeights(C, c, K, 1e-3);
    double diagSum = 0.0;
    for (int i = 0; i < K; ++i) diagSum += (C[i][i] > 0.0 ? C[i][i] : 0.0);
    if (diagSum <= kSolveNumericalFloor) continue;
    const double meanDiag = diagSum / static_cast<double>(K);
    const double reg = (std::max)(1e-3 * meanDiag, kSolveNumericalFloor);
    double A[kMaxBlendRefs][kMaxBlendRefs] = {}, grad[kMaxBlendRefs] = {}, sumW = 0.0;
    for (int i = 0; i < K; ++i)
     for (int j = 0; j < K; ++j)
      A[i][j] = 0.5 * (C[i][j] + C[j][i]) + (i == j ? reg : 0.0);
    for (int i = 0; i < K; ++i)
    {
     Assert::IsTrue(r.weights[i] >= -1e-12);
     sumW += r.weights[i];
     grad[i] = -c[i];
     for (int j = 0; j < K; ++j) grad[i] += A[i][j] * r.weights[j];
    }
    Assert::IsTrue(sumW <= 1.0 + 1e-12);
    double mu = 0.0;
    if (sumW > 1.0 - 1e-9)
    {
     double wPos = 0.0, muAcc = 0.0;
     for (int i = 0; i < K; ++i)
      if (r.weights[i] > 1e-9) { muAcc += r.weights[i] * (-grad[i]); wPos += r.weights[i]; }
     if (wPos > 0.0) mu = (std::max)(0.0, muAcc / wPos);
     ++boundaryCount;
    }
    else if (sumW > 1e-9) ++interiorCount;
    const double normScale = (std::max)(1.0, meanDiag);
    for (int i = 0; i < K; ++i)
    {
     const double dual = (grad[i] + mu) / normScale;
     if (r.weights[i] > 1e-7) Assert::IsTrue(std::fabs(dual) < 1e-9);
     else Assert::IsTrue(dual > -1e-9);
    }
   }
   Assert::IsTrue(boundaryCount > 32 && interiorCount > 32);
  }

  BEGIN_TEST_METHOD_ATTRIBUTE(P105GpuPass1ABandRingMaskSyncedWithCpuHomographyFallbackAndKalmanAnchor)
   TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
  END_TEST_METHOD_ATTRIBUTE()
  TEST_METHOD(P105GpuPass1ABandRingMaskSyncedWithCpuHomographyFallbackAndKalmanAnchor)
  {
   WarpContext wc;
   wc.AssertReady();
   const int w = 64, h = 64, cw = w / kCanonicalBlockPx, ch = h / kCanonicalBlockPx;
   const ActiveRect full = ActiveRect::Full(w, h);
   auto makeScene = [&](int shiftX, double amp) -> TdV2Plane {
    TdV2Plane p(w, h, 320.0);
    for (int y = 0; y < h; ++y)
     for (int x = 0; x < w; ++x)
     {
      const bool inFg = (y >= 16 && y < 48 && (x - shiftX) >= 16 && (x - shiftX) < 48);
      const double sx = inFg ? static_cast<double>(x - shiftX) : static_cast<double>(x);
      p.at(x, y) = (inFg ? 620.0 : 260.0) + amp * std::cos(2.0 * kPi * sx / 5.5) * std::cos(2.0 * kPi * y / 5.5);
     }
    return p;
   };
   const TdV2Plane curRec = makeScene(0, 8.0), prevClean = makeScene(-12, 28.0), nextClean = makeScene(12, 28.0);
   CellMotionField mvPrev = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
   CellMotionField mvNext = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
   for (int cy = 1; cy <= 2; ++cy)
    for (int cx = 1; cx <= 2; ++cx)
    {
     const size_t ci = static_cast<size_t>(cy * cw + cx);
     mvPrev.vx[ci] = -12.0; mvPrev.camVx[ci] = -12.0;
     mvNext.vx[ci] = 12.0;  mvNext.camVx[ci] = 12.0;
    }
   Config cfgRing = MakePreset(Preset::RealTime, Mode::On);
   ApplyRealTime4k60Speedups(cfgRing);
   cfgRing.sourceBits = 10; cfgRing.enableEvidenceMotionGate = false; cfgRing.hBandTopSigma = 0.75;
   Config cfgNoRing = cfgRing; cfgNoRing.enableBandRingCache = false;
   VpSkeleton::PlTexBackend backend(wc.gpu);
   VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
   Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
    TdV2GpuEngine::ArenaRequestsForConfig(wc.gpu, w, h, cfgRing), VpSkeleton::Tier::T2)));
   const auto curF = PlaneToFloats(curRec), prevF = PlaneToFloats(prevClean), nextF = PlaneToFloats(nextClean);
   OwnedTex tCur(wc.gpu), tPrev(wc.gpu), tNext(wc.gpu), tOutRing(wc.gpu), tOutNoRing(wc.gpu);
   tCur.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, curF.data());
   tPrev.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, prevF.data());
   tNext.tex = CreateFloatTex(wc.gpu, w, h, 1, true, false, nextF.data());
   tOutRing.tex = CreateFloatTex(wc.gpu, w, h, 1, true, true, nullptr);
   tOutNoRing.tex = CreateFloatTex(wc.gpu, w, h, 1, true, true, nullptr);
   LumaGpuGuard gRing(wc.gpu, cfgRing), gNoRing(wc.gpu, cfgNoRing);
   arena.BeginFrame();
   Assert::IsTrue(gRing.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 300u, tPrev.tex, full, 10, &arena));
   Assert::IsTrue(gRing.engine.PrecomputeBandRingFrame(wc.gpu, wc.dispatch, 302u, tNext.tex, full, 10, &arena));
   GpuFrameInput gi{};
   gi.seq = 301u; gi.w = w; gi.h = h; gi.activeRect = full;
   gi.receivedYTex = tCur.tex; gi.cleanYTex = tCur.tex; gi.hasCleanSplit = true;
   gi.hasStepPrior = true; gi.estimatedStepDelta = 18.0;
   gi.prevPeak.cleanTex = tPrev.tex; gi.prevPeak.cleanSeq = 300u; gi.prevPeak.motion = &mvPrev;
   gi.prevPeak.cameraHomography = Homography3x3::Identity(true);
   gi.nextPeak.cleanTex = tNext.tex; gi.nextPeak.cleanSeq = 302u; gi.nextPeak.motion = &mvNext;
   gi.nextPeak.cameraHomography = Homography3x3::Identity(true);
   GpuFrameOutput goRing{}, goNoRing{};
   goRing.outputYTex = tOutRing.tex; goNoRing.outputYTex = tOutNoRing.tex;
   arena.BeginFrame();
   Assert::IsTrue(gRing.engine.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, goRing, &arena) && goRing.succeeded);
   arena.BeginFrame();
   Assert::IsTrue(gNoRing.engine.ProcessFrameGpu(wc.gpu, wc.dispatch, gi, goNoRing, &arena) && goNoRing.succeeded);
   Assert::AreEqual(uint64_t(0u), goRing.bandRingServedRefs);
   Assert::AreEqual(uint64_t(2u), goRing.bandRingWarpFallbackRefs);
   TdV2Plane pRing, pNoRing;
   Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutRing.tex, w, h, pRing));
   Assert::IsTrue(TdV2::Gpu::Detail::DownloadPlaneR32F(wc.gpu, tOutNoRing.tex, w, h, pNoRing));
   Assert::IsTrue(MaxAbsPlaneDiff(pRing, pNoRing) <= 1e-4);
   wc.AssertCleanLog("P105GpuPass1ABandRingMaskSyncedWithCpuHomographyFallbackAndKalmanAnchor");
  }
	};
}
}
