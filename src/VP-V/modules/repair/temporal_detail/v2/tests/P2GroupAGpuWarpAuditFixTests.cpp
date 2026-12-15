// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Wave 1 Prompt 10 (P2 Group A) Independent Adversarial D3D11 / libplacebo WARP GPU Test Suite:
//   - M2-10: PhotometricRefinerGpu::Refine on D3D11 WARP — clean low-noise pair (S_FILT == 0) reports
//            LastFilterEngagedForTest() == false, matches CPU PhotometricRefine within <= 1e-9, completes
//            bounded Collect(..., wait=true) without hang, and skips 13+ filtered setup dispatches when
//            minGradientCodes == 0.0 (LastSubmittedDispatchesForTest()), while heavy-grain high-sigma input
//            (S_FILT == 1 contrast/negative control) engages LastFilterEngagedForTest() == true with <= 1e-9 CPU parity.
//   - M3-09: FastObjectGpu on D3D11 WARP — 90-code Cb/Cr stadium touchline / LED perimeter board under
//            camSigmaPx = 0.45f matches patched CPU Stage A with 0 false directional streak triggers vs
//            unregularized camSigmaPx = 0.0f negative control triggering directional streak cells.
//   - M4-10: TdV2::Gpu::TdV2ChromaGpuEngine on D3D11 / libplacebo WARP (SC-12 TD_CH_LEAN_REUSE):
//            (1) 2-ref steady-state luma weights (lumaActiveRefCount = 2, w_prev = 1/3, w_next = 1/3) fed to
//                1-ref chroma (prevPeak only, K_chroma = 1) renormalizes effective restoration weight to
//                w_0 ~ 0.50 (~1.5x stronger than the un-renormalized 0.333 negative control at lumaActiveRefCount = 1);
//            (2) Isoluminant high-chroma 4:2:0 edge (flat luma -> tiny lumaCellDiagC, strong Cb/Cr spatial gradient
//                with sub-pel chroma innovation) prevents premature Huber clamping via the local 4:2:0 chroma
//                gradient floor compared to a flat-chroma cell negative control with identical tiny lumaCellDiagC.

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefine.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefineGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/SharedTestPlCache.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace P2GroupAGpuWarpDetail
	{
		using Microsoft::WRL::ComPtr;
		constexpr double kPi = 3.14159265358979323846;

		// Scoped deterministic D3D11 WARP CS 5.0 device (torn down on stack exit, never under DLL loader lock).
		struct ScopedD3D11WarpDevice
		{
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11DeviceContext> context;

			ScopedD3D11WarpDevice()
			{
				const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
				D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
				HRESULT hr = D3D11CreateDevice(
					nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
					levels, 2, D3D11_SDK_VERSION, &device, &gotLevel, &context);
				if (FAILED(hr))
				{
					hr = D3D11CreateDevice(
						nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
						levels + 1, 1, D3D11_SDK_VERSION, &device, &gotLevel, &context);
				}
				Assert::IsTrue(SUCCEEDED(hr) && device != nullptr && context != nullptr,
					L"D3D11CreateDevice(D3D_DRIVER_TYPE_WARP) failed");
			}

			ScopedD3D11WarpDevice(const ScopedD3D11WarpDevice&) = delete;
			ScopedD3D11WarpDevice& operator=(const ScopedD3D11WarpDevice&) = delete;
		};

		// Scoped deterministic libplacebo D3D11 WARP context for TdV2ChromaGpuEngine tests.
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

		struct ScopedPlWarpContext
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
					auto* self = static_cast<ScopedPlWarpContext*>(priv);
					if (self->capturedLog.size() < 65536u)
					{
						self->capturedLog += msg;
						self->capturedLog += "\n";
					}
				}
			}

			ScopedPlWarpContext()
			{
				pl_log_params lp = pl_log_default_params;
				lp.log_level = PL_LOG_WARN;
				lp.log_cb = &ScopedPlWarpContext::OnPlLog;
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

			~ScopedPlWarpContext()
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

			ScopedPlWarpContext(const ScopedPlWarpContext&) = delete;
			ScopedPlWarpContext& operator=(const ScopedPlWarpContext&) = delete;
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			explicit ScopedPlTex(pl_gpu g) : gpu(g) {}
			~ScopedPlTex()
			{
				if (gpu != nullptr && tex != nullptr)
					pl_tex_destroy(gpu, &tex);
			}
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
		};

		struct ScopedChromaGpuEngine
		{
			pl_gpu gpu = nullptr;
			TdV2::Gpu::TdV2ChromaGpuEngine engine;
			explicit ScopedChromaGpuEngine(pl_gpu g, const TdV2::Config& cfg) : gpu(g), engine(cfg) {}
			~ScopedChromaGpuEngine() { engine.Release(gpu); }
			ScopedChromaGpuEngine(const ScopedChromaGpuEngine&) = delete;
			ScopedChromaGpuEngine& operator=(const ScopedChromaGpuEngine&) = delete;
		};

		// Deterministic SplitMix64 + band-limited plane-wave synthetic luma renderer for M2-10.
		struct WaveTerm
		{
			double kx = 0.0;
			double ky = 0.0;
			double ph = 0.0;
			double amp = 0.0;
		};

		inline uint64_t NextMix64(uint64_t& state)
		{
			uint64_t z = (state += 0x9E3779B97F4A7C15ull);
			z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
			z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
			return z ^ (z >> 31);
		}

		inline std::vector<WaveTerm> BuildBandLimitedWaves(uint64_t seed, double s, double totalAmp)
		{
			uint64_t st = seed;
			std::vector<WaveTerm> waves;
			const int count = 12;
			double sum = 0.0;
			for (int k = 0; k < count; ++k)
			{
				const double lambdaLuma = 6.0 * std::pow(64.0 / 6.0, static_cast<double>(k) / static_cast<double>(count - 1));
				const double lambda = lambdaLuma * s;
				const double u1 = static_cast<double>(NextMix64(st) >> 11) * (1.0 / 9007199254740992.0);
				const double u2 = static_cast<double>(NextMix64(st) >> 11) * (1.0 / 9007199254740992.0);
				const double ang = 2.0 * kPi * u1;
				WaveTerm w;
				w.kx = (2.0 * kPi / lambda) * std::cos(ang);
				w.ky = (2.0 * kPi / lambda) * std::sin(ang);
				w.ph = 2.0 * kPi * u2;
				w.amp = std::sqrt(lambdaLuma);
				sum += w.amp;
				waves.push_back(w);
			}
			for (size_t k = 0; k < waves.size(); ++k)
				waves[k].amp *= totalAmp / sum;
			return waves;
		}

		inline std::vector<uint8_t> RenderShiftedLuma8(
			int w, int h, double s, const std::vector<WaveTerm>& waves,
			double shiftX, double shiftY, uint64_t noiseSeed, double noiseAmp)
		{
			std::vector<double> acc(static_cast<size_t>(w) * static_cast<size_t>(h), 128.0);
			std::vector<double> sx(static_cast<size_t>(w)), cxv(static_cast<size_t>(w));
			std::vector<double> sy(static_cast<size_t>(h)), cy(static_cast<size_t>(h));
			for (size_t k = 0; k < waves.size(); ++k)
			{
				const WaveTerm& wv = waves[k];
				const double ph = wv.ph - wv.kx * shiftX - wv.ky * shiftY;
				for (int i = 0; i < w; ++i)
				{
					const double X = s * (static_cast<double>(i) + 0.5);
					sx[static_cast<size_t>(i)] = std::sin(wv.kx * X);
					cxv[static_cast<size_t>(i)] = std::cos(wv.kx * X);
				}
				for (int j = 0; j < h; ++j)
				{
					const double Y = s * (static_cast<double>(j) + 0.5);
					sy[static_cast<size_t>(j)] = std::sin(wv.ky * Y + ph);
					cy[static_cast<size_t>(j)] = std::cos(wv.ky * Y + ph);
				}
				for (int j = 0; j < h; ++j)
				{
					double* row = &acc[static_cast<size_t>(j) * static_cast<size_t>(w)];
					const double a = wv.amp * cy[static_cast<size_t>(j)];
					const double bb = wv.amp * sy[static_cast<size_t>(j)];
					for (int i = 0; i < w; ++i)
						row[i] += sx[static_cast<size_t>(i)] * a + cxv[static_cast<size_t>(i)] * bb;
				}
			}
			std::vector<uint8_t> out(acc.size(), 0u);
			for (size_t idx = 0; idx < acc.size(); ++idx)
			{
				uint64_t hState = noiseSeed * 0x100000001B3ull + idx;
				const uint32_t hv = static_cast<uint32_t>(NextMix64(hState) >> 32);
				const double noise = noiseAmp * (static_cast<double>(hv & 0xFFFFu) / 32767.5 - 1.0);
				const double clamped = (std::min)(255.0, (std::max)(0.0, std::floor(acc[idx] + noise + 0.5)));
				out[idx] = static_cast<uint8_t>(clamped);
			}
			return out;
		}

		inline bool SamePhotometricRefineBytes(const CameraModel::RefineResult& a, const CameraModel::RefineResult& b)
		{
			return std::memcmp(a.model.h, b.model.h, sizeof(a.model.h)) == 0 &&
				a.model.type == b.model.type &&
				a.status == b.status &&
				std::memcmp(&a.gain, &b.gain, sizeof(double)) == 0 &&
				std::memcmp(&a.offset, &b.offset, sizeof(double)) == 0 &&
				std::memcmp(&a.residualBefore, &b.residualBefore, sizeof(double)) == 0 &&
				std::memcmp(&a.residualAfter, &b.residualAfter, sizeof(double)) == 0 &&
				std::memcmp(&a.robustSigma, &b.robustSigma, sizeof(double)) == 0 &&
				std::memcmp(&a.correctionPx, &b.correctionPx, sizeof(double)) == 0 &&
				std::memcmp(&a.lastStepPx, &b.lastStepPx, sizeof(double)) == 0 &&
				a.iterations == b.iterations &&
				a.candidates == b.candidates &&
				a.pixels == b.pixels &&
				a.maskUsed == b.maskUsed;
		}

		inline void AssertPhotometricCpuGpuParity1e9(
			const CameraModel::RefineResult& rc,
			const CameraModel::RefineResult& rg,
			const CameraModel::Rect& pic,
			double sourcePxPerPixel)
		{
			const double s = sourcePxPerPixel > 0.0 ? sourcePxPerPixel : 1.0;
			const double diag = std::sqrt(
				static_cast<double>(pic.Width()) * static_cast<double>(pic.Width()) +
				static_cast<double>(pic.Height()) * static_cast<double>(pic.Height()));
			const double dCorner = CameraModel::MaxCornerDifference(rg.model, rc.model, pic) * diag / s;
			double dH = 0.0;
			for (int q = 0; q < 9; ++q)
				dH = (std::max)(dH, std::fabs(rg.model.h[q] - rc.model.h[q]));
			const double dGain = std::fabs(rg.gain - rc.gain);
			const double dOffset = std::fabs(rg.offset - rc.offset);
			const double dBefore = std::fabs(rg.residualBefore - rc.residualBefore);
			const double dAfter = std::fabs(rg.residualAfter - rc.residualAfter);
			const double dSigma = std::fabs(rg.robustSigma - rc.robustSigma);

			Assert::IsTrue(rg.status == rc.status, L"M2-10: GPU status must match CPU PhotometricRefine");
			Assert::AreEqual(rc.candidates, rg.candidates, L"M2-10: GPU candidates must match CPU");
			Assert::AreEqual(rc.pixels, rg.pixels, L"M2-10: GPU pixels must match CPU");
			Assert::AreEqual(rc.iterations, rg.iterations, L"M2-10: GPU iterations must match CPU");
			Assert::IsTrue(rg.maskUsed == rc.maskUsed, L"M2-10: GPU maskUsed must match CPU");
			Assert::IsTrue(rg.model.type == rc.model.type, L"M2-10: GPU model.type must match CPU");
			Assert::IsTrue(dH <= 1e-9, L"M2-10: GPU model h[] must match CPU PhotometricRefine within <= 1e-9");
			Assert::IsTrue(dCorner <= 1e-9, L"M2-10: GPU corner displacement must match CPU within <= 1e-9 engine px");
			Assert::IsTrue(dGain <= 1e-9, L"M2-10: GPU gain must match CPU within <= 1e-9");
			Assert::IsTrue(dOffset <= 1e-9, L"M2-10: GPU offset must match CPU within <= 1e-9");
			Assert::IsTrue(dBefore <= 1e-9 && dAfter <= 1e-9, L"M2-10: GPU residuals must match CPU within <= 1e-9");
			Assert::IsTrue(dSigma <= 1e-9, L"M2-10: GPU robustSigma must match CPU within <= 1e-9");
		}
	}

	TEST_CLASS(P2GroupAGpuWarpAuditFixTests)
	{
	public:
		// =================================================================================================
		// M2-10 (GpuWarp): PhotometricRefinerGpu clean (S_FILT == 0) vs heavy-grain (S_FILT == 1) filter
		// gate, <= 1e-9 CPU parity, bounded Collect(wait=true), and minGradientCodes = 0 dispatch skip.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M210PhotometricRefineGpuCleanVsFilteredGateDispatchSkipAndCpuParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M210PhotometricRefineGpuCleanVsFilteredGateDispatchSkipAndCpuParity)
		{
			using namespace P2GroupAGpuWarpDetail;
			using namespace CameraModel;

			ScopedD3D11WarpDevice warp;
			RefineUploadInput upload;
			std::string why;
			Assert::IsTrue(upload.Init(warp.device.Get(), &why), L"RefineUploadInput::Init failed on WARP");

			const int frameW = 960;
			const int frameH = 540;
			const int w = 480;
			const int h = 270;
			const double s = 2.0;
			const double tx = 2.25;
			const double ty = 0.75;
			const Rect pic{ 0, 0, frameW, frameH };
			const std::vector<WaveTerm> waves = BuildBandLimitedWaves(931u, s, 90.0);

			Params start;
			start.type = ModelType::Translation;
			start.h[2] = tx + 0.20;
			start.h[5] = ty - 0.15;

			// 1. Clean low-noise pair (noiseAmp = 0.0 -> S_FILT == 0):
			const std::vector<uint8_t> cleanA = RenderShiftedLuma8(w, h, s, waves, 0.0, 0.0, 932u, 0.0);
			const std::vector<uint8_t> cleanB = RenderShiftedLuma8(w, h, s, waves, tx, ty, 933u, 0.0);
			LumaPairView cleanView;
			cleanView.from.data8 = cleanA.data(); cleanView.from.width = w; cleanView.from.height = h; cleanView.from.stride = w;
			cleanView.to.data8 = cleanB.data();   cleanView.to.width = w;   cleanView.to.height = h;   cleanView.to.stride = w;
			cleanView.sourcePxPerPixel = s;
			cleanView.codeScale = 1.0;

			RefineOptions optDefault;
			optDefault.targetPixels = 10000;
			optDefault.quadrantMinShare = 0.05;
			optDefault.tukeyBiweight = true;
			Assert::IsTrue(optDefault.minGradientCodes > 0.0);

			const RefineResult rcClean = PhotometricRefine(start, cleanView, pic, InlierMask(), optDefault);
			Assert::IsTrue(rcClean.status == RefineStatus::Refined, L"Clean CPU PhotometricRefine must succeed");
			Assert::IsTrue(rcClean.robustSigma <= (0.5 * std::sqrt(2.0)) * optDefault.minGradientCodes,
				L"Premise: clean pair robustSigma must lie below the S_FILT binomial pre-filter gate");

			PhotometricRefinerGpu gpuDefault(optDefault);
			Assert::IsTrue(gpuDefault.Init(warp.device.Get(), &why), L"PhotometricRefinerGpu::Init failed on WARP");

			RefineGpuLuma glClean;
			upload.Set(cleanView);
			Assert::IsTrue(upload.Prepare(warp.context.Get(), &glClean, &why), L"RefineUploadInput::Prepare failed on clean pair");

			// Explicit Submit + bounded Collect(wait=true) completion without hang:
			Assert::IsTrue(gpuDefault.Submit(warp.context.Get(), start, glClean, pic, InlierMask()),
				L"M2-10: Submit on clean low-noise pair must succeed");
			Assert::IsTrue(gpuDefault.Pending(), L"Submit must leave one result pending before Collect");
			RefineResult rgCleanCollect;
			Assert::IsTrue(gpuDefault.Collect(warp.context.Get(), /*wait=*/true, &rgCleanCollect),
				L"M2-10: Collect(..., wait=true) must complete cleanly without hang");
			Assert::IsFalse(gpuDefault.Pending(), L"Pending() must clear after Collect(wait=true)");
			Assert::IsTrue(gpuDefault.LastFailure() == RefineGpuFailure::None, L"GPU LastFailure must be None");
			Assert::IsFalse(gpuDefault.LastFilterEngagedForTest(),
				L"M2-10: Clean low-noise pair (S_FILT == 0) must report LastFilterEngagedForTest() == false");

			const RefineResult rgCleanRefine = gpuDefault.Refine(warp.context.Get(), start, glClean, pic, InlierMask());
			Assert::IsFalse(gpuDefault.LastFilterEngagedForTest(),
				L"M2-10: PhotometricRefinerGpu::Refine on clean pair must report LastFilterEngagedForTest() == false");
			Assert::IsTrue(SamePhotometricRefineBytes(rgCleanCollect, rgCleanRefine),
				L"M2-10: Submit+Collect(wait=true) and Refine() must be byte-equal on WARP");
			AssertPhotometricCpuGpuParity1e9(rcClean, rgCleanRefine, pic, s);
			const int64_t dispatchesCleanDefault = static_cast<int64_t>(gpuDefault.LastSubmittedDispatchesForTest());
			Assert::IsTrue(dispatchesCleanDefault > 0, L"LastSubmittedDispatchesForTest() must record positive dispatches");

			// 2. Heavy-grain high-sigma contrast / negative control (noiseAmp = 8.0 -> S_FILT == 1):
			const std::vector<uint8_t> noisyA = RenderShiftedLuma8(w, h, s, waves, 0.0, 0.0, 932u, 8.0);
			const std::vector<uint8_t> noisyB = RenderShiftedLuma8(w, h, s, waves, tx, ty, 933u, 8.0);
			LumaPairView noisyView = cleanView;
			noisyView.from.data8 = noisyA.data();
			noisyView.to.data8 = noisyB.data();

			const RefineResult rcNoisy = PhotometricRefine(start, noisyView, pic, InlierMask(), optDefault);
			Assert::IsTrue(rcNoisy.status == RefineStatus::Refined, L"Noisy CPU PhotometricRefine must succeed");
			Assert::IsTrue(rcNoisy.robustSigma > (0.5 * std::sqrt(2.0)) * optDefault.minGradientCodes,
				L"Negative control premise: heavy-grain pair robustSigma must exceed the S_FILT gate");

			RefineGpuLuma glNoisy;
			upload.Set(noisyView);
			Assert::IsTrue(upload.Prepare(warp.context.Get(), &glNoisy, &why), L"RefineUploadInput::Prepare failed on noisy pair");

			const RefineResult rgNoisy = gpuDefault.Refine(warp.context.Get(), start, glNoisy, pic, InlierMask());
			Assert::IsTrue(gpuDefault.LastFilterEngagedForTest(),
				L"M2-10 negative/contrast control: noisy high-sigma pair (S_FILT == 1) must engage LastFilterEngagedForTest() == true");
			AssertPhotometricCpuGpuParity1e9(rcNoisy, rgNoisy, pic, s);
			const int64_t dispatchesUnfilteredPlusFiltered = static_cast<int64_t>(gpuDefault.LastSubmittedDispatchesForTest());

			// 3. minGradientCodes = 0.0 statically disables S_FILT and skips 13+ filtered dispatches (kGate + kPre + 11-pass select/resid):
			RefineOptions optZeroGrad = optDefault;
			optZeroGrad.minGradientCodes = 0.0;
			const RefineResult rcZeroGrad = PhotometricRefine(start, cleanView, pic, InlierMask(), optZeroGrad);
			Assert::IsTrue(rcZeroGrad.status == RefineStatus::Refined);

			// Re-upload cleanView because upload.Prepare(noisyView) overwrote upload's internal textures.
			upload.Set(cleanView);
			Assert::IsTrue(upload.Prepare(warp.context.Get(), &glClean, &why), L"RefineUploadInput::Prepare failed on clean pair re-upload");
			PhotometricRefinerGpu gpuZeroGrad(optZeroGrad);
			Assert::IsTrue(gpuZeroGrad.Init(warp.device.Get(), &why), L"PhotometricRefinerGpu(minGradientCodes=0) Init failed");
			const RefineResult rgZeroGrad = gpuZeroGrad.Refine(warp.context.Get(), start, glClean, pic, InlierMask());
			Assert::IsFalse(gpuZeroGrad.LastFilterEngagedForTest(),
				L"M2-10: minGradientCodes = 0 must never engage binomial pre-filter");
			AssertPhotometricCpuGpuParity1e9(rcZeroGrad, rgZeroGrad, pic, s);

			const int64_t dispatchesMinGradZero = static_cast<int64_t>(gpuZeroGrad.LastSubmittedDispatchesForTest());
			Assert::IsTrue(dispatchesMinGradZero > 0 && dispatchesMinGradZero <= dispatchesCleanDefault,
				L"M2-10: minGradientCodes = 0 must submit positive dispatches not exceeding minGradientCodes > 0");
			Assert::IsTrue(dispatchesUnfilteredPlusFiltered - dispatchesMinGradZero >= 13,
				L"M2-10: minGradientCodes = 0 must skip >= 13 filtered setup dispatches vs unfiltered+filtered total");
		}

		// =================================================================================================
		// M3-09 (GpuWarp): FastObjectGpu CS 5.0 WARP parity on the 90-code stadium touchline / LED board
		// scene under camSigmaPx = 0.45f vs unregularized camSigmaPx = 0.0f negative control.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M309FastObjectGpuTouchlineDirectionalChordChromaRegularizationParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M309FastObjectGpuTouchlineDirectionalChordChromaRegularizationParity)
		{
			using namespace P2GroupAGpuWarpDetail;
			using namespace FastObjects;

			ScopedD3D11WarpDevice warp;

			const int hw = 128;
			const int hh = 64;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const float stepNorm = 90.0f / 255.0f;
			const double grainSigma = 0.0025;
			const double jitterHalfPx = 0.38;

			std::vector<float> yP(n, 0.50f), yC(n, 0.50f), yN(n, 0.50f);
			std::vector<float> cbP(n, 0.0f), cbC(n, 0.0f), cbN(n, 0.0f);
			std::vector<float> crP(n, 0.0f), crC(n, 0.0f), crN(n, 0.0f);

			auto evalTouchlineChroma = [&](double yHalf) -> float
			{
				return static_cast<float>(0.5 * static_cast<double>(stepNorm) * std::tanh((yHalf - 33.5) / 1.8));
			};

			for (int y = 0; y < hh; ++y)
			{
				const float c0 = evalTouchlineChroma(static_cast<double>(y));
				const float cJ = evalTouchlineChroma(static_cast<double>(y) - jitterHalfPx);
				for (int x = 0; x < hw; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);
					cbP[idx] = c0; crP[idx] = -c0;
					cbC[idx] = cJ; crC[idx] = -cJ;
					cbN[idx] = c0; crN[idx] = -c0;
				}
			}

			CameraModel::Params ident;
			ident.type = CameraModel::ModelType::Translation;

			ResidualInput cpuIn;
			cpuIn.lumaPrev = yP.data(); cpuIn.lumaCur = yC.data(); cpuIn.lumaNext = yN.data();
			cpuIn.cbPrev = cbP.data();  cpuIn.cbCur = cbC.data();  cpuIn.cbNext = cbN.data();
			cpuIn.crPrev = crP.data();  cpuIn.crCur = crC.data();  cpuIn.crNext = crN.data();
			cpuIn.width = hw;
			cpuIn.height = hh;
			cpuIn.sourceScale = 2.0f;
			cpuIn.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
			cpuIn.camPrevToCur = ident;
			cpuIn.camCurToNext = ident;
			cpuIn.camPrevUsable = true;
			cpuIn.camNextUsable = true;
			cpuIn.camSigmaPx = 0.45;
			cpuIn.uniformGrainSigma = grainSigma;
			cpuIn.uniformChromaGrainSigma = grainSigma;

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = true;
			cfg.enableDirectionalStreakFilter = true;

			ResidualWorkspace wsCpu;
			ResidualOutput outCpu;
			Assert::IsTrue(DetectFastObjectBlobs(cfg, cpuIn, wsCpu, outCpu), L"CPU Stage A failed");

			FastObjectGpu gpu;
			FastObjectGpuUploader uploader;
			std::string why;
			Assert::IsTrue(gpu.Init(warp.device.Get(), &why), L"FastObjectGpu::Init failed on WARP");
			Assert::IsTrue(uploader.Init(warp.device.Get(), &why), L"FastObjectGpuUploader::Init failed on WARP");

			// 1. Regularized camSigmaPx = 0.45f: both GPU and CPU must suppress 100% of false touchline streak triggers!
			GpuResidualInput gpuIn;
			Assert::IsTrue(uploader.Upload(warp.context.Get(), cfg, cpuIn, gpuIn, &why), L"FastObjectGpuUploader::Upload failed");
			GpuReadbackResult gpuRes;
			Assert::IsTrue(gpu.RunSync(warp.context.Get(), cfg, gpuIn, gpuRes, 1u), L"FastObjectGpu::RunSync failed");
			Assert::IsTrue(gpu.LastFailure() == GpuFailure::None && gpuRes.abstainReason == AbstainReason::None);
			Assert::IsTrue(gpuRes.chromaUsed, L"GPU chroma residual path must be active");

			uint32_t gpuStreakCells = 0u;
			for (uint32_t i = 0u; i < gpuRes.cellCount; ++i)
			{
				if ((gpuRes.cells[i].Flags() & 32u) != 0u)
					++gpuStreakCells;
			}
			Assert::AreEqual(0u, gpuStreakCells,
				L"M3-09 (GpuWarp): FastObjectGpu must report 0 streak-triggered cells on jittered 90-code touchline");
			Assert::AreEqual(outCpu.dirStreakTriggeredCells, gpuStreakCells,
				L"M3-09 (GpuWarp): CPU dirStreakTriggeredCells must match GPU WARP 1:1 (0 == 0)");

			ResidualWorkspace wsExtract;
			ResidualOutput outExtract;
			Assert::IsTrue(ExtractBlobsFromGpuCells(cfg, cpuIn, gpuRes, wsExtract, outExtract));
			Assert::AreEqual(0u, outExtract.dirStreakTriggeredCells);
			Assert::AreEqual(0u, outExtract.blobCount);
			Assert::AreEqual(outCpu.blobCount, outExtract.blobCount, L"M3-09: CPU and GPU blobCount must both be 0");

			// 2. Mandatory in-test GPU negative control: removing camera jitter regularization (camSigmaPx = 0.0)
			//    exposes the unregularized noise-only denominator and triggers false streak cells along the touchline!
			ResidualInput cpuUnregIn = cpuIn;
			cpuUnregIn.camSigmaPx = 0.0;
			GpuResidualInput gpuUnregIn;
			Assert::IsTrue(uploader.Upload(warp.context.Get(), cfg, cpuUnregIn, gpuUnregIn, &why));
			GpuReadbackResult gpuUnregRes;
			Assert::IsTrue(gpu.RunSync(warp.context.Get(), cfg, gpuUnregIn, gpuUnregRes, 2u));
			uint32_t unregStreakCells = 0u;
			for (uint32_t i = 0u; i < gpuUnregRes.cellCount; ++i)
			{
				if ((gpuUnregRes.cells[i].Flags() & 32u) != 0u)
					++unregStreakCells;
			}
			Assert::IsTrue(gpuUnregRes.totalActiveCells > 0u && unregStreakCells >= 16u,
				L"Negative control: without gradient regularization (camSigmaPx=0), touchline chroma step triggers >= 16 streak cells on GPU");

			uploader.Release();
			gpu.Release();
		}

		// =================================================================================================
		// M4-10 (GpuWarp): TdV2ChromaGpuEngine SC-12 TD_CH_LEAN_REUSE:
		//   Part 1: K_luma = 2 (w_prev = 1/3, w_next = 1/3) -> K_chroma = 1 (prevPeak only) renormalizes
		//           effective chroma restoration weight to w_0 ~ 0.50 (~1.5x vs 0.333 negative control).
		//   Part 2: Isoluminant high-chroma 4:2:0 edge (tiny lumaCellDiagC, strong Cb/Cr spatial gradient
		//           with sub-pel innovation) prevents premature Huber clamping vs flat-chroma negative control.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M410TdV2ChromaGpuLeanReuseActiveRefRenormAndIsoluminantEdgeHuberFloor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M410TdV2ChromaGpuLeanReuseActiveRefRenormAndIsoluminantEdgeHuberFloor)
		{
			using namespace P2GroupAGpuWarpDetail;
			using namespace TdV2;
			using namespace TdV2::Gpu;

			ScopedPlWarpContext ctx;
			ctx.AssertReady();

			const pl_fmt fmtRG32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RG32F);
			const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::RGBA32F);
			Assert::IsNotNull(fmtRG32, L"RG32F format missing on WARP");
			Assert::IsNotNull(fmtRGBA32, L"RGBA32F format missing on WARP");

			const int lumaW = 128;
			const int lumaH = 64;
			const int cellPx = 16;
			const int cw = lumaW / cellPx; // 8
			const int ch = lumaH / cellPx; // 4
			const int cW = lumaW / 2;      // 64 (4:2:0 coded grid)
			const int cH = lumaH / 2;      // 32
			const ActiveRect full = ActiveRect::Full(lumaW, lumaH);
			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			ScopedPlTex recUvTex(ctx.gpu), prevUvTex(ctx.gpu), outCodedDeltaTex(ctx.gpu), outDelivUvTex(ctx.gpu);
			ScopedPlTex lumaWeightsTex(ctx.gpu), lumaDiagTex(ctx.gpu), cellPriorTex(ctx.gpu);
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, recUvTex.tex, cW, cH, fmtRG32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, prevUvTex.tex, cW, cH, fmtRG32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outCodedDeltaTex.tex, cW, cH, fmtRG32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, outDelivUvTex.tex, cW, cH, fmtRGBA32, true, true, false, true));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, lumaWeightsTex.tex, 3 * cw, ch, fmtRGBA32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, lumaDiagTex.tex, 3 * cw, ch, fmtRGBA32, true, false, true, false));
			Assert::IsTrue(Detail::EnsureTex(ctx.gpu, cellPriorTex.tex, cw, ch, fmtRGBA32, true, false, true, false));

			std::vector<float> priorZeroBuf(static_cast<size_t>(cw * ch * 4), 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(cw * ch); ++i)
				priorZeroBuf[i * 4u + 2u] = 1.0f; // cellStepScale = 1.0
			Assert::IsTrue(Detail::UploadFloats(ctx.gpu, cellPriorTex.tex, priorZeroBuf.data()));

			auto uploadUv = [&](pl_tex tex, const TdV2Plane& cb, const TdV2Plane& cr)
			{
				std::vector<float> buf(static_cast<size_t>(cW * cH * 2), 0.0f);
				for (size_t i = 0; i < cb.v.size(); ++i)
				{
					buf[i * 2u + 0u] = static_cast<float>(cb.v[i]);
					buf[i * 2u + 1u] = static_cast<float>(cr.v[i]);
				}
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, tex, buf.data()));
			};

			auto downloadCodedDelta = [&](TdV2Plane& outCb, TdV2Plane& outCr)
			{
				std::vector<float> buf(static_cast<size_t>(cW * cH * 2), 0.0f);
				Assert::IsTrue(Detail::DownloadFloats(ctx.gpu, outCodedDeltaTex.tex, buf.data()));
				outCb = TdV2Plane(cW, cH, 0.0);
				outCr = TdV2Plane(cW, cH, 0.0);
				for (size_t i = 0; i < outCb.v.size(); ++i)
				{
					outCb.v[i] = static_cast<double>(buf[i * 2u + 0u]);
					outCr.v[i] = static_cast<double>(buf[i * 2u + 1u]);
				}
			};

			Config leanCfg = MakePreset(Preset::Reference, Mode::On);
			leanCfg.chromaReuseLumaWeights = true;
			leanCfg.enableLeanChromaLumaReuse = true;
			leanCfg.enablePerCornerHuber = true;
			leanCfg.enableAnchoredCarry = false;
			leanCfg.enableDpbDetailBankV2 = false;
			leanCfg.enableLongAnchor = false;
			leanCfg.enableGpuCounterSummary = false;

			ScopedChromaGpuEngine chromaGuard(ctx.gpu, leanCfg);
			const RefRole twoRefRoles[kMaxBlendRefs] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::Carry, RefRole::Carry };

			// ---------------------------------------------------------------------------------------------
			// Part 1: 2-ref steady-state luma weights (K_luma = 2: w_prev = 1/3, w_next = 1/3) supplied to
			//         1-ref chroma (prevPeak only, nextPeak absent -> K_chroma = 1).
			// ---------------------------------------------------------------------------------------------
			{
				const double curCbVal = 508.0;
				const double prevCbVal = 512.0;
				const double trueDiffCb = prevCbVal - curCbVal; // +4.0 codes (< 3.188 band-0 statistical bound)
				TdV2Plane curCb(cW, cH, curCbVal), curCr(cW, cH, 512.0);
				TdV2Plane prevCb(cW, cH, prevCbVal), prevCr(cW, cH, 512.0);
				uploadUv(recUvTex.tex, curCb, curCr);
				uploadUv(prevUvTex.tex, prevCb, prevCr);

				// Large lumaCellDiagC (1000.0) isolates pure weight renormalization without Huber taper.
				std::vector<float> largeDiagBuf(static_cast<size_t>(3 * cw * ch * 4), 1000.0f);
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, lumaDiagTex.tex, largeDiagBuf.data()));

				// Positive M4-10 case: K_luma = 2 with (w_prev = 1/3, w_next = 1/3), K_chroma = 1 (only prevPeak bound).
				std::vector<float> wTwoRefBuf(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(3 * cw * ch); ++i)
				{
					wTwoRefBuf[i * 4u + 0u] = 1.0f / 3.0f; // slot 0: PrevPeak (present in chroma)
					wTwoRefBuf[i * 4u + 1u] = 1.0f / 3.0f; // slot 1: NextPeak (missing in chroma -> must renormalize w_0 -> (1/3)/(1 - 1/3) = 0.50!)
				}
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, lumaWeightsTex.tex, wTwoRefBuf.data()));

				ChromaGpuInput gIn{};
				gIn.seq = 100u;
				gIn.lumaW = lumaW;
				gIn.lumaH = lumaH;
				gIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
				gIn.codedSubsampling = ChromaSubsampling::Yuv420;
				gIn.siting = SitingSpec::Left();
				gIn.activeRect = full;
				gIn.receivedTex = recUvTex.tex;
				gIn.cleanUvTex = recUvTex.tex;
				gIn.hasCleanSplit = true;
				gIn.prevPeak.cleanUvTex = prevUvTex.tex;
				gIn.prevPeak.lumaMotion = &stillMf;
				gIn.prevPeak.isExactCopyOfCurrent = false;
				// nextPeak intentionally omitted (K_chroma = 1)!
				gIn.cellPriorTex = cellPriorTex.tex;
				gIn.hasStepPrior = true;
				gIn.estimatedStepDelta = 64.0;
				gIn.lumaCellWeightsTex = lumaWeightsTex.tex;
				gIn.lumaCellDiagCTex = lumaDiagTex.tex;
				gIn.lumaRefRoles = twoRefRoles;
				gIn.lumaActiveRefCount = 2;

				ChromaGpuOutput gOut{};
				gOut.outCodedDeltaTex = outCodedDeltaTex.tex;
				gOut.outDeliveredUvTex = outDelivUvTex.tex;

				chromaGuard.engine.Reset();
				Assert::IsTrue(chromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gIn, gOut, nullptr, nullptr),
					L"M4-10 Part 1 ProcessChromaGpu failed");
				Assert::IsTrue(gOut.succeeded && gOut.usedLeanLumaReuse && gOut.activeRefCount == 1u,
					L"M4-10 Part 1 must run SC-12 lean luma reuse with K_chroma == 1");

				TdV2Plane deltaCbRenorm, deltaCrRenorm;
				downloadCodedDelta(deltaCbRenorm, deltaCrRenorm);
				const double wEffRenorm = deltaCbRenorm.at(cW / 2, cH / 2) / trueDiffCb;

				// Mandatory in-test negative control: lumaActiveRefCount = 1 with w_0 = 1/3 (no missing luma ref -> un-renormalized 0.3333).
				std::vector<float> wOneRefBuf(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(3 * cw * ch); ++i)
					wOneRefBuf[i * 4u + 0u] = 1.0f / 3.0f;
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, lumaWeightsTex.tex, wOneRefBuf.data()));

				ChromaGpuInput gInNeg = gIn;
				gInNeg.seq = 101u;
				gInNeg.lumaActiveRefCount = 1;
				ChromaGpuOutput gOutNeg{};
				gOutNeg.outCodedDeltaTex = outCodedDeltaTex.tex;
				gOutNeg.outDeliveredUvTex = outDelivUvTex.tex;

				chromaGuard.engine.Reset();
				Assert::IsTrue(chromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, gInNeg, gOutNeg, nullptr, nullptr),
					L"M4-10 Part 1 negative control ProcessChromaGpu failed");
				Assert::IsTrue(gOutNeg.succeeded && gOutNeg.usedLeanLumaReuse && gOutNeg.activeRefCount == 1u);

				TdV2Plane deltaCbNeg, deltaCrNeg;
				downloadCodedDelta(deltaCbNeg, deltaCrNeg);
				const double wEffNoRenorm = deltaCbNeg.at(cW / 2, cH / 2) / trueDiffCb;

				Assert::AreEqual(1.0 / 3.0, wEffNoRenorm, 0.02,
					L"Negative control: lumaActiveRefCount=1 with w=1/3 must keep effective weight ~0.333");
				Assert::AreEqual(0.50, wEffRenorm, 0.025,
					L"M4-10: K_luma=2 (w=1/3, 1/3) -> K_chroma=1 must renormalize effective chroma weight to w_0 ~ 0.50");
				const double ratio = wEffRenorm / (std::max)(1e-9, wEffNoRenorm);
				Assert::IsTrue(ratio >= 1.44 && ratio <= 1.56,
					L"M4-10: Active-subset renormalization must deliver ~1.5x stronger chroma restoration than un-renormalized 0.333");
			}

			// ---------------------------------------------------------------------------------------------
			// Part 2: Isoluminant high-chroma 4:2:0 edge (flat luma -> tiny lumaCellDiagC = 0.01, strong
			//         Cb/Cr spatial gradient with sub-pel innovation) vs flat-chroma cell negative control.
			// ---------------------------------------------------------------------------------------------
			{
				// Flat luma cell variance: lumaCellDiagC = 0.01 -> luma-only Huber knee = 3 * sqrt(0.01) = 0.30 codes!
				std::vector<float> tinyLumaDiagBuf(static_cast<size_t>(3 * cw * ch * 4), 0.01f);
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, lumaDiagTex.tex, tinyLumaDiagBuf.data()));

				std::vector<float> wHalfBuf(static_cast<size_t>(3 * cw * ch * 4), 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(3 * cw * ch); ++i)
					wHalfBuf[i * 4u + 0u] = 0.50f;
				Assert::IsTrue(Detail::UploadFloats(ctx.gpu, lumaWeightsTex.tex, wHalfBuf.data()));

				// Sharp isoluminant 4:2:0 chroma edge centred at coded x = 32.0 (slope ~112.5 codes/coded-px on Cb and Cr)
				// with sub-pel 0.20 coded-px (0.40 luma-px) chroma innovation between cur and prev (~22.4 codes diff at x = 32).
				const int probeX = cW / 2; // 32
				const int probeY = cH / 2; // 16
				TdV2Plane edgeCurCb(cW, cH, 512.0), edgeCurCr(cW, cH, 512.0);
				TdV2Plane edgePrevCb(cW, cH, 512.0), edgePrevCr(cW, cH, 512.0);
				for (int y = 0; y < cH; ++y)
				{
					for (int x = 0; x < cW; ++x)
					{
						const double dPrev = 180.0 * std::tanh((static_cast<double>(x) - 32.0) / 1.6);
						const double dCur = 180.0 * std::tanh((static_cast<double>(x) - 32.20) / 1.6);
						edgePrevCb.at(x, y) = 512.0 + dPrev;
						edgePrevCr.at(x, y) = 512.0 - dPrev;
						edgeCurCb.at(x, y) = 512.0 + dCur;
						edgeCurCr.at(x, y) = 512.0 - dCur;
					}
				}
				const double edgeDiffCb = edgePrevCb.at(probeX, probeY) - edgeCurCb.at(probeX, probeY); // > +20 codes
				Assert::IsTrue(std::fabs(edgeDiffCb) > 18.0, L"Isoluminant sub-pel chroma edge innovation must exceed 18 codes");

				uploadUv(recUvTex.tex, edgeCurCb, edgeCurCr);
				uploadUv(prevUvTex.tex, edgePrevCb, edgePrevCr);

				ChromaGpuInput edgeIn{};
				edgeIn.seq = 200u;
				edgeIn.lumaW = lumaW;
				edgeIn.lumaH = lumaH;
				edgeIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
				edgeIn.codedSubsampling = ChromaSubsampling::Yuv420;
				edgeIn.siting = SitingSpec::Left();
				edgeIn.activeRect = full;
				edgeIn.receivedTex = recUvTex.tex;
				edgeIn.cleanUvTex = recUvTex.tex;
				edgeIn.hasCleanSplit = true;
				edgeIn.prevPeak.cleanUvTex = prevUvTex.tex;
				edgeIn.prevPeak.lumaMotion = &stillMf;
				edgeIn.prevPeak.isExactCopyOfCurrent = false;
				edgeIn.cellPriorTex = cellPriorTex.tex;
				edgeIn.hasStepPrior = true;
				edgeIn.estimatedStepDelta = 64.0;
				edgeIn.lumaCellWeightsTex = lumaWeightsTex.tex;
				edgeIn.lumaCellDiagCTex = lumaDiagTex.tex;
				edgeIn.lumaRefRoles = twoRefRoles;
				edgeIn.lumaActiveRefCount = 1;

				ChromaGpuOutput edgeOut{};
				edgeOut.outCodedDeltaTex = outCodedDeltaTex.tex;
				edgeOut.outDeliveredUvTex = outDelivUvTex.tex;

				chromaGuard.engine.Reset();
				Assert::IsTrue(chromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, edgeIn, edgeOut, nullptr, nullptr),
					L"M4-10 Part 2 isoluminant edge ProcessChromaGpu failed");
				Assert::IsTrue(edgeOut.succeeded && edgeOut.usedLeanLumaReuse);

				TdV2Plane edgeDeltaCb, edgeDeltaCr;
				downloadCodedDelta(edgeDeltaCb, edgeDeltaCr);
				const double absEdgeDeltaCb = std::fabs(edgeDeltaCb.at(probeX, probeY));
				const double absEdgeDeltaCr = std::fabs(edgeDeltaCr.at(probeX, probeY));

				// Mandatory in-test negative control: flat-chroma cell (0 spatial chroma gradient) with the EXACT same
				// tiny lumaCellDiagC = 0.01 and exact same pixel innovation magnitude edgeDiffCb (~22.4 codes).
				TdV2Plane flatCurCb(cW, cH, 512.0 - edgeDiffCb), flatCurCr(cW, cH, 512.0 + edgeDiffCb);
				TdV2Plane flatPrevCb(cW, cH, 512.0), flatPrevCr(cW, cH, 512.0);
				uploadUv(recUvTex.tex, flatCurCb, flatCurCr);
				uploadUv(prevUvTex.tex, flatPrevCb, flatPrevCr);

				ChromaGpuInput flatIn = edgeIn;
				flatIn.seq = 201u;
				ChromaGpuOutput flatOut{};
				flatOut.outCodedDeltaTex = outCodedDeltaTex.tex;
				flatOut.outDeliveredUvTex = outDelivUvTex.tex;

				chromaGuard.engine.Reset();
				Assert::IsTrue(chromaGuard.engine.ProcessChromaGpu(ctx.gpu, ctx.dispatch, flatIn, flatOut, nullptr, nullptr),
					L"M4-10 Part 2 flat-chroma negative control ProcessChromaGpu failed");
				Assert::IsTrue(flatOut.succeeded && flatOut.usedLeanLumaReuse);

				TdV2Plane flatDeltaCb, flatDeltaCr;
				downloadCodedDelta(flatDeltaCb, flatDeltaCr);
				const double absFlatDeltaCb = std::fabs(flatDeltaCb.at(probeX, probeY));
				const double absFlatDeltaCr = std::fabs(flatDeltaCr.at(probeX, probeY));

				Assert::IsTrue(absFlatDeltaCb < 0.60 && absFlatDeltaCr < 0.60,
					L"Negative control: flat-chroma cell with tiny lumaCellDiagC=0.01 must be Huber-clamped (< 0.60 codes)");
				Assert::IsTrue(absEdgeDeltaCb > 0.25 * std::fabs(edgeDiffCb) && absEdgeDeltaCr > 0.25 * std::fabs(edgeDiffCb),
					L"M4-10: Local 4:2:0 chroma gradient floor on isoluminant edge must prevent premature Huber clamping");
				Assert::IsTrue(absEdgeDeltaCb > 5.0 * absFlatDeltaCb && absEdgeDeltaCr > 5.0 * absFlatDeltaCr,
					L"M4-10: Isoluminant 4:2:0 edge restoration must exceed flat-chroma tiny-diagC clamp by > 5x on both Cb & Cr");
			}
			ctx.AssertCleanLog("M410TdV2ChromaGpuLeanReuseActiveRefRenormAndIsoluminantEdgeHuberFloor");
		}
	};
}
