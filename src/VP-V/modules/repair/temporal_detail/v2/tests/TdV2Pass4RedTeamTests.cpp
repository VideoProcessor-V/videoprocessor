// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Pass 4 Cross-Model Adversarial Red-Team Test Suite (Carbon High, Rule 8 TEST-ONLY):
// Covers Pass 4 Orthogonal Bi-Prediction (U_perp^clean + Asymmetric Parseval Delta E^+ + Q3 A2e + DPB H_L(0)=1.0),
// Continuum Motion / Occlusion / Trajectory Dilation / Bokeh H-Gate / P10g Quant-Floor / RealTime L+M-Only,
// Per-Pixel 3x3 P7/P9 Camera Homography Warp, Forensic Peak v2 ({2,3,4,5,6,8,12,16} + 3+5 Secondary Phase +
// Sliding-Window Median Innovation + AlignedSharpness Precision Gate), and 1:1 CPU vs GPU (WARP + Hardware NVIDIA
// RTX 3050 Ti) Parity + Persistent VRAM Accounting + Band-Ring hasNonFinite Safety, with mandatory same-input
// negative controls, zero invented constants, and zero source-text grep tests.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <dxgi1_4.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Metrics.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2Pass4RedNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;

	static std::wstring WMsg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static std::string ToLowerAscii(std::string s)
	{
		for (char& c : s)
		{
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
		}
		return s;
	}

	static bool ContainsCaseInsensitive(const std::string& hay, const std::string& needle)
	{
		return ToLowerAscii(hay).find(ToLowerAscii(needle)) != std::string::npos;
	}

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
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");

			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.force_software = true;
			dp.allow_software = true;
			d3d11 = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			gpu = d3d11->gpu;
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");

			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
		}

		~WarpContext()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
	};

	struct HardwareNvidiaContext
	{
		pl_log log = nullptr;
		IDXGIAdapter1* boundAdapter = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		std::string adapterDescription;
		uint32_t vendorId = 0;

		bool TryInitHardwareNvidia(std::string& outReason)
		{
			IDXGIFactory1* factory = nullptr;
			const HRESULT hrFac = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
			if (FAILED(hrFac) || factory == nullptr)
			{
				outReason = "CreateDXGIFactory1 failed";
				return false;
			}

			IDXGIAdapter1* chosen = nullptr;
			for (UINT idx = 0;; ++idx)
			{
				IDXGIAdapter1* cand = nullptr;
				if (factory->EnumAdapters1(idx, &cand) == DXGI_ERROR_NOT_FOUND)
					break;
				DXGI_ADAPTER_DESC1 desc{};
				if (SUCCEEDED(cand->GetDesc1(&desc)))
				{
					char utf8Name[256] = {};
					WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8Name, sizeof(utf8Name) - 1, nullptr, nullptr);
					const bool isSw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
					                  (desc.VendorId == 0x1414 && desc.DeviceId == 0x8C);
					if (!isSw && desc.VendorId == 0x10DE)
					{
						chosen = cand;
						adapterDescription = utf8Name;
						vendorId = desc.VendorId;
						break;
					}
				}
				cand->Release();
			}
			factory->Release();
			if (chosen == nullptr)
			{
				outReason = "no non-software NVIDIA DXGI adapter (VendorId 0x10DE) found";
				return false;
			}
			boundAdapter = chosen;

			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			if (log == nullptr)
			{
				outReason = "pl_log_create failed";
				return false;
			}

			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.adapter = boundAdapter;
			dp.allow_software = false;
			dp.force_software = false;
			dp.min_feature_level = D3D_FEATURE_LEVEL_11_0;
			d3d11 = pl_d3d11_create(log, &dp);
			if (d3d11 == nullptr || d3d11->software || d3d11->gpu == nullptr)
			{
				outReason = "pl_d3d11_create failed on hardware NVIDIA adapter";
				return false;
			}
			gpu = d3d11->gpu;
			dispatch = pl_dispatch_create(log, gpu);
			if (dispatch == nullptr)
			{
				outReason = "pl_dispatch_create failed on hardware NVIDIA adapter";
				return false;
			}
			Assert::IsFalse(d3d11->software, L"HardwareNvidiaContext bound software adapter instead of hardware GPU");
			Assert::AreEqual(0x10DEu, vendorId, L"Bound hardware adapter VendorId must be NVIDIA (0x10DE)");
			return true;
		}

		~HardwareNvidiaContext()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (boundAdapter) boundAdapter->Release();
			if (log) pl_log_destroy(&log);
		}
	};

	struct LumaGpuGuard
	{
		pl_gpu gpu;
		TdV2GpuEngine eng;
		LumaGpuGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
		~LumaGpuGuard() { eng.Release(gpu); }
	};

	struct ChromaGpuGuard
	{
		pl_gpu gpu;
		TdV2ChromaGpuEngine eng;
		ChromaGpuGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
		~ChromaGpuGuard() { eng.Release(gpu); }
	};

	struct ArenaGuard
	{
		VpSkeleton::PlTexBackend backend;
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena;
		explicit ArenaGuard(pl_gpu g) : backend(g), arena(backend) {}
		~ArenaGuard() { arena.Release(); }
	};

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard() = default;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		TexGuard(const TexGuard&) = delete;
		TexGuard& operator=(const TexGuard&) = delete;
		TexGuard(TexGuard&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.tex = nullptr; }
		TexGuard& operator=(TexGuard&& o) noexcept
		{
			if (this != &o)
			{
				if (tex && gpu) pl_tex_destroy(gpu, &tex);
				gpu = o.gpu;
				tex = o.tex;
				o.tex = nullptr;
			}
			return *this;
		}
		~TexGuard()
		{
			if (tex && gpu) pl_tex_destroy(gpu, &tex);
		}
	};

	static TexGuard UploadR32Tex(pl_gpu gpu, const TdV2Plane& p, bool storable = false, bool readable = true)
	{
		pl_tex_params tp{};
		tp.w = p.w;
		tp.h = p.h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		tp.sampleable = true;
		tp.storable = storable;
		tp.host_writable = true;
		tp.host_readable = readable;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"UploadR32Tex create failed");
		std::vector<float> buf(p.v.size());
		for (size_t i = 0; i < p.v.size(); ++i)
			buf[i] = static_cast<float>(p.v[i]);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"UploadR32Tex upload failed");
		return TexGuard(gpu, t);
	}

	static TexGuard CreateStorableTex(pl_gpu gpu, int w, int h, VpSkeleton::TexFormat fmt, bool readable = true)
	{
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, fmt);
		tp.sampleable = true;
		tp.storable = true;
		tp.host_writable = false;
		tp.host_readable = readable;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"CreateStorableTex failed");
		return TexGuard(gpu, t);
	}

	static TexGuard UploadUvPairTex(pl_gpu gpu, const TdV2Plane& cb, const TdV2Plane& cr)
	{
		Assert::IsTrue(cb.w == cr.w && cb.h == cr.h);
		pl_tex_params tp{};
		tp.w = cb.w;
		tp.h = cb.h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		tp.sampleable = true;
		tp.storable = false;
		tp.host_writable = true;
		tp.host_readable = false;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"UploadUvPairTex create failed");
		std::vector<float> buf(cb.v.size() * 2u);
		for (size_t i = 0; i < cb.v.size(); ++i)
		{
			buf[i * 2u + 0u] = static_cast<float>(cb.v[i]);
			buf[i * 2u + 1u] = static_cast<float>(cr.v[i]);
		}
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"UploadUvPairTex upload failed");
		return TexGuard(gpu, t);
	}

	static TdV2Plane DownloadR32Tex(pl_gpu gpu, pl_tex t)
	{
		TdV2Plane p(t->params.w, t->params.h, 0.0);
		std::vector<float> buf(p.v.size(), 0.0f);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_download(gpu, &x), L"DownloadR32Tex failed");
		for (size_t i = 0; i < p.v.size(); ++i)
			p.v[i] = static_cast<double>(buf[i]);
		return p;
	}

	static void DownloadUvRgbaTex(pl_gpu gpu, pl_tex t, TdV2Plane& outCb, TdV2Plane& outCr)
	{
		outCb = TdV2Plane(t->params.w, t->params.h, 0.0);
		outCr = TdV2Plane(t->params.w, t->params.h, 0.0);
		std::vector<float> buf(outCb.v.size() * 4u, 0.0f);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_download(gpu, &x), L"DownloadUvRgbaTex failed");
		for (size_t i = 0; i < outCb.v.size(); ++i)
		{
			outCb.v[i] = static_cast<double>(buf[i * 4u + 0u]);
			outCr.v[i] = static_cast<double>(buf[i * 4u + 1u]);
		}
	}

	static double EvalRichMaster(double x, double y, int w)
	{
		const double low = 340.0 + 2.2 * x + 1.3 * y + 80.0 / (1.0 + std::exp(-(x - 0.5 * w) * 0.45));
		const double mid = 36.0 * std::sin(0.41 * x + 0.22 * y) + 24.0 * std::cos(0.35 * y - 0.27 * x);
		const double fine = 20.0 * std::sin(1.48 * x - 0.82 * y) + 15.0 * std::cos(1.64 * y + 0.71 * x);
		return (std::max)(64.0, (std::min)(960.0, low + mid + fine));
	}

	static double EvalChromaMasterCb(double x, double y, int cW)
	{
		const double step = 512.0 + 110.0 * std::tanh((x - 0.5 * cW) * 0.65);
		const double tex = 26.0 * std::sin(0.48 * x + 0.31 * y) + 14.0 * std::cos(1.25 * x - 0.90 * y);
		return (std::max)(96.0, (std::min)(928.0, step + tex));
	}

	static double EvalChromaMasterCr(double x, double y, int cH)
	{
		const double step = 512.0 - 95.0 * std::tanh((y - 0.5 * cH) * 0.60);
		const double tex = 22.0 * std::cos(0.44 * x - 0.36 * y) + 13.0 * std::sin(1.18 * y + 0.84 * x);
		return (std::max)(96.0, (std::min)(928.0, step + tex));
	}

	static TdV2Plane SampleRichMasterGrid(int w, int h, double shiftX = 0.0, double shiftY = 0.0)
	{
		TdV2Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				p.at(x, y) = EvalRichMaster(static_cast<double>(x) + shiftX, static_cast<double>(y) + shiftY, w);
		return p;
	}

	static TdV2Plane AddZeroMeanUniformNoise(const TdV2Plane& src, double step, uint32_t seed)
	{
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> uni(-0.5 * step, 0.5 * step);
		TdV2Plane out = src;
		for (double& v : out.v)
			v = (std::max)(64.0, (std::min)(960.0, v + uni(rng)));
		return out;
	}

	static TdV2Plane BoxBlur3x3(const TdV2Plane& src, int passes = 1)
	{
		TdV2Plane cur = src;
		for (int it = 0; it < passes; ++it)
		{
			TdV2Plane nxt(cur.w, cur.h, 0.0);
			for (int y = 0; y < cur.h; ++y)
			{
				const int ym = (std::max)(0, y - 1);
				const int yp = (std::min)(cur.h - 1, y + 1);
				for (int x = 0; x < cur.w; ++x)
				{
					const int xm = (std::max)(0, x - 1);
					const int xp = (std::min)(cur.w - 1, x + 1);
					nxt.at(x, y) = (
						cur.at(xm, ym) + 2.0 * cur.at(x, ym) + cur.at(xp, ym) +
						2.0 * cur.at(xm, y) + 4.0 * cur.at(x, y) + 2.0 * cur.at(xp, y) +
						cur.at(xm, yp) + 2.0 * cur.at(x, yp) + cur.at(xp, yp)) / 16.0;
				}
			}
			cur = std::move(nxt);
		}
		return cur;
	}

	static double PlaneMseRegion(const TdV2Plane& a, const TdV2Plane& b, int x0, int y0, int x1, int y1)
	{
		double sumSq = 0.0;
		size_t cnt = 0;
		for (int y = y0; y < y1; ++y)
		{
			for (int x = x0; x < x1; ++x)
			{
				const double d = a.at(x, y) - b.at(x, y);
				sumSq += d * d;
				++cnt;
			}
		}
		return cnt > 0 ? (sumSq / static_cast<double>(cnt)) : 0.0;
	}

	static double PlanePsnrDeltaDb(
		const TdV2Plane& master,
		const TdV2Plane& rec,
		const TdV2Plane& out,
		int x0, int y0, int x1, int y1,
		int sourceBits = 10)
	{
		const double peak = PeakCodeForBits(sourceBits);
		const double mseRec = PlaneMseRegion(master, rec, x0, y0, x1, y1);
		const double mseOut = PlaneMseRegion(master, out, x0, y0, x1, y1);
		double dbRec = 0.0, dbOut = 0.0;
		Assert::IsTrue(ComputePsnrDb(mseRec, peak, dbRec), L"ComputePsnrDb(rec) failed");
		Assert::IsTrue(ComputePsnrDb(mseOut, peak, dbOut), L"ComputePsnrDb(out) failed");
		return dbOut - dbRec;
	}

	static double MaxAbsPlaneDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		Assert::IsTrue(a.w == b.w && a.h == b.h && a.v.size() == b.v.size(), L"Plane dimension mismatch");
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
		return m;
	}

	// Build 3x3 camera homography mapping current pixel (x, y) -> reference pixel (sx, sy) for a rigid
	// camera zoom (`scale`) + rotation (`angleRad`) around optical center `(cx, cy)`.
	static void BuildZoomRotateHomography(double cx, double cy, double scale, double angleRad, double outH[9])
	{
		const double c = scale * std::cos(angleRad);
		const double s = scale * std::sin(angleRad);
		outH[0] = c;
		outH[1] = -s;
		outH[2] = cx - c * cx + s * cy;
		outH[3] = s;
		outH[4] = c;
		outH[5] = cy - s * cx - c * cy;
		outH[6] = 0.0;
		outH[7] = 0.0;
		outH[8] = 1.0;
	}

	// Shared CPU vs GPU 1:1 Pass 4 Parity + VRAM Accounting + Band-Ring hasNonFinite Safety Runner
	// (invoked identically on Microsoft WARP and on physical NVIDIA GeForce RTX 3050 Ti D3D11 hardware).
	static void RunPass4GpuParityAndSafetySuite(pl_gpu gpu, pl_dispatch dispatch)
	{
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const size_t nCells = static_cast<size_t>(cw * ch);

		// -----------------------------------------------------------------
		// (1) Bi-prediction sign-inversion (including mid-ramp -C_12 ~ se0
		//     transition zone & blurrier-ref abstention) + Bokeh H-gate + P10g dust:
		// -----------------------------------------------------------------
		const TdV2Plane master = SampleRichMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane sharpRef = AddZeroMeanUniformNoise(master, 2.0, 4101u);
		const TdV2Plane softRef = AddZeroMeanUniformNoise(BoxBlur3x3(master, 2), 14.0, 4102u);

		// Construct mixed valley:
		// - Row 0: strong bi-prediction valley (0.5*sharpRef + 0.5*softRef + e_own, deep C_12 < 0)
		// - Row 1: mid-ramp bi-prediction transition (-C_12 ~ 1.0 * se_0, catches 2x ramp mismatch!)
		// - Row 2: sharp current vs blurrier references (cleanRefE < cleanCurE -> must NOT smudge!)
		std::mt19937 rng41(4103u);
		std::uniform_real_distribution<double> ownDither(-4.0, 4.0);
		std::uniform_real_distribution<double> midDither(-7.5, 7.5);
		TdV2Plane curMixed(w, h, 0.0);
		TdV2Plane refPrevMixed = sharpRef;
		TdV2Plane refNextMixed = softRef;
		const TdV2Plane blurBothA = AddZeroMeanUniformNoise(BoxBlur3x3(master, 2), 6.0, 4104u);
		const TdV2Plane blurBothB = AddZeroMeanUniformNoise(BoxBlur3x3(master, 2), 6.0, 4105u);
		for (int y = 0; y < h; ++y)
		{
			const int cy = y / cellPx;
			for (int x = 0; x < w; ++x)
			{
				if (cy == 0)
				{
					curMixed.at(x, y) = 0.5 * sharpRef.at(x, y) + 0.5 * softRef.at(x, y) + ownDither(rng41);
				}
				else if (cy == 1)
				{
					curMixed.at(x, y) = 0.5 * sharpRef.at(x, y) + 0.5 * softRef.at(x, y) + midDither(rng41);
				}
				else
				{
					curMixed.at(x, y) = master.at(x, y);
					refPrevMixed.at(x, y) = blurBothA.at(x, y);
					refNextMixed.at(x, y) = blurBothB.at(x, y);
				}
			}
		}

		CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		// Give cell (0, 0) slow span-normalized motion (0.5 px/f over frameSpan = 4) and cell (3, 0) fastObjectMask = 1.
		stillMv.cls[0] = RegionMotionClass::Object;
		stillMv.vx[0] = 0.0;
		stillMv.vy[0] = 0.0;
		std::vector<uint8_t> fastMask(nCells, 0u);
		fastMask[3] = 1u;
		std::vector<double> cleanDustGrainVar(nCells, 1e-4); // 0.01-code dust (<< 2 * baseQuantVar)

		Config cfgPar = MakePreset(Preset::Reference, Mode::On);
		cfgPar.pixelBoundKappa = 2.0;
		cfgPar.skipFineBandInBokeh = true;

		TdV2ReferenceEngine cpuEng(cfgPar);
		FrameProcessInput fIn;
		fIn.seq = 1u;
		fIn.receivedY = curMixed;
		fIn.hasCleanSplit = true;
		fIn.cleanY = curMixed;
		fIn.retainedGrainVar = cleanDustGrainVar;
		fIn.hasStepPrior = true;
		fIn.estimatedStepDelta = 10.0;
		fIn.fastObjectMask = &fastMask;
		fIn.prevPeak.cleanPlane = &refPrevMixed;
		fIn.prevPeak.motion = &stillMv;
		fIn.prevPeak.frameSpan = 4;
		fIn.nextPeak.cleanPlane = &refNextMixed;
		fIn.nextPeak.motion = &stillMv;
		fIn.nextPeak.frameSpan = 4;
		StandInRegistry cpuSi;
		const FrameProcessResult cpuRes = cpuEng.ProcessFrame(fIn, &cpuSi);

		ArenaGuard ag(gpu);
		Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(gpu, w, h, cfgPar), VpSkeleton::Tier::T2)));
		LumaGpuGuard gEng(gpu, cfgPar);
		TexGuard tCur = UploadR32Tex(gpu, curMixed);
		TexGuard tPrev = UploadR32Tex(gpu, refPrevMixed);
		TexGuard tNext = UploadR32Tex(gpu, refNextMixed);
		TexGuard tOutY = CreateStorableTex(gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOutCl = CreateStorableTex(gpu, w, h, VpSkeleton::TexFormat::R32F);

		GpuFrameInput gi{};
		gi.seq = 1u;
		gi.w = w;
		gi.h = h;
		gi.receivedYTex = tCur.tex;
		gi.cleanYTex = tCur.tex;
		gi.hasCleanSplit = true;
		gi.retainedGrainVar = cleanDustGrainVar;
		gi.hasStepPrior = true;
		gi.estimatedStepDelta = 10.0;
		gi.fastObjectMask = &fastMask;
		gi.prevPeak.cleanTex = tPrev.tex;
		gi.prevPeak.cleanSeq = 100u;
		gi.prevPeak.motion = &stillMv;
		gi.prevPeak.frameSpan = 4;
		gi.nextPeak.cleanTex = tNext.tex;
		gi.nextPeak.cleanSeq = 101u;
		gi.nextPeak.motion = &stillMv;
		gi.nextPeak.frameSpan = 4;

		GpuFrameOutput go{};
		go.outputYTex = tOutY.tex;
		go.outputCleanTex = tOutCl.tex;
		go.readbackCellDiagnostics = true;
		StandInRegistry gpuSi;
		ag.arena.BeginFrame();
		Assert::IsTrue(gEng.eng.ProcessFrameGpu(gpu, dispatch, gi, go, &ag.arena, &gpuSi));

		const TdV2Plane gpuOutY = DownloadR32Tex(gpu, tOutY.tex);
		const double maxDiffPar = MaxAbsPlaneDiff(cpuRes.outputY, gpuOutY);
		Assert::IsTrue(maxDiffPar <= 0.12,
			WMsg("Pass 4 CPU vs GPU Luma parity maxAbsDiff=%.5f codes exceeded 0.12", maxDiffPar).c_str());
		Assert::AreEqual(cpuRes.fastObjectMaskedCells, go.fastObjectMaskedCells, L"fastObjectMaskedCells CPU vs GPU mismatch");
		Assert::AreEqual(static_cast<size_t>(1), go.fastObjectMaskedCells, L"Expected 1 fastObjectMasked cell");
		Assert::IsTrue(gpuSi.IsActive(StandInKind::FastObjectMaskActive), L"GPU must engage FastObjectMaskActive");

		// Verify sharp row 2 (y in [32, 48)) was NOT smudged by blurrier refs on GPU either!
		const double mseSharpCur = PlaneMseRegion(master, curMixed, 0, 32, w, h);
		const double mseSharpGpu = PlaneMseRegion(master, gpuOutY, 0, 32, w, h);
		Assert::IsTrue(mseSharpGpu <= mseSharpCur + 1e-4,
			WMsg("GPU smudged sharp current frame using blurrier refs: mseCur=%.6f mseGpu=%.6f", mseSharpCur, mseSharpGpu).c_str());

		// -----------------------------------------------------------------
		// (2) RealTime L+M-only CPU vs GPU Parity (H untouched, Layer-4 skipped):
		// -----------------------------------------------------------------
		Config cfgLm = MakePreset(Preset::RealTime, Mode::On);
		cfgLm.realTimeLmOnly = true;
		cfgLm.pixelBoundKappa = 2.0;
		TdV2ReferenceEngine cpuLm(cfgLm);
		StandInRegistry cpuLmSi;
		const FrameProcessResult cpuLmRes = cpuLm.ProcessFrame(fIn, &cpuLmSi);

		ArenaGuard agLm(gpu);
		Assert::IsTrue(agLm.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(gpu, w, h, cfgLm), VpSkeleton::Tier::T2)));
		LumaGpuGuard gLm(gpu, cfgLm);
		GpuFrameOutput goLm{};
		goLm.outputYTex = tOutY.tex;
		goLm.outputCleanTex = tOutCl.tex;
		goLm.readbackCellDiagnostics = true;
		StandInRegistry gpuLmSi;
		agLm.arena.BeginFrame();
		Assert::IsTrue(gLm.eng.ProcessFrameGpu(gpu, dispatch, gi, goLm, &agLm.arena, &gpuLmSi));
		const TdV2Plane gpuLmOut = DownloadR32Tex(gpu, tOutY.tex);
		Assert::IsTrue(goLm.realTimeLmOnlyActive && cpuLmRes.realTimeLmOnlyActive, L"realTimeLmOnlyActive must be true on CPU & GPU");
		Assert::AreEqual(static_cast<size_t>(0), goLm.guardViolationCells, L"realTimeLmOnly must skip Layer-4 guard on GPU");
		Assert::IsTrue(gpuLmSi.IsActive(StandInKind::RealTimeLmOnlyActive), L"GPU must engage RealTimeLmOnlyActive");

		// Compare against Reference CPU L+M-only within RealTime half-res L shortcut tolerance:
		Config cfgRefLm = MakePreset(Preset::Reference, Mode::On);
		cfgRefLm.realTimeLmOnly = true;
		cfgRefLm.pixelBoundKappa = 2.0;
		LumaGpuGuard gRefLm(gpu, cfgRefLm);
		TdV2ReferenceEngine cpuRefLm(cfgRefLm);
		const FrameProcessResult cpuRefLmRes = cpuRefLm.ProcessFrame(fIn);
		GpuFrameOutput goRefLm{};
		goRefLm.outputYTex = tOutY.tex;
		goRefLm.readbackCellDiagnostics = true;
		ag.arena.BeginFrame();
		Assert::IsTrue(gRefLm.eng.ProcessFrameGpu(gpu, dispatch, gi, goRefLm, &ag.arena));
		const TdV2Plane gpuRefLmOut = DownloadR32Tex(gpu, tOutY.tex);
		const double maxDiffLmRef = MaxAbsPlaneDiff(cpuRefLmRes.outputY, gpuRefLmOut);
		Assert::IsTrue(maxDiffLmRef <= 0.08,
			WMsg("Reference realTimeLmOnly CPU vs GPU maxAbsDiff=%.5f exceeded 0.08", maxDiffLmRef).c_str());
		(void)gpuLmOut;

		// -----------------------------------------------------------------
		// (3) 3x3 Camera Homography Warp CPU vs GPU Parity (Luma + 4:2:0 Chroma):
		// -----------------------------------------------------------------
		double hPrev9[9] = {}, hNext9[9] = {};
		BuildZoomRotateHomography(0.5 * w, 0.5 * h, 1.015, 1.0 * kPi / 180.0, hPrev9);
		BuildZoomRotateHomography(0.5 * w, 0.5 * h, 1.0 / 1.015, -1.0 * kPi / 180.0, hNext9);
		std::array<double, 9> hPrevArr{}, hNextArr{};
		for (int i = 0; i < 9; ++i)
		{
			hPrevArr[static_cast<size_t>(i)] = hPrev9[i];
			hNextArr[static_cast<size_t>(i)] = hNext9[i];
		}

		const int cW = w / 2, cH = h / 2;
		TdV2Plane curCb(cW, cH, 0.0), curCr(cW, cH, 0.0);
		TdV2Plane prevCb(cW, cH, 0.0), prevCr(cW, cH, 0.0);
		TdV2Plane nextCb(cW, cH, 0.0), nextCr(cW, cH, 0.0);
		for (int uy = 0; uy < cH; ++uy)
		{
			for (int ux = 0; ux < cW; ++ux)
			{
				const double lx = 2.0 * static_cast<double>(ux);
				const double ly = 2.0 * static_cast<double>(uy) + 0.5; // Left siting: (+0.0, +0.5) luma offset
				curCb.at(ux, uy) = EvalChromaMasterCb(lx * 0.5, ly * 0.5, cW);
				curCr.at(ux, uy) = EvalChromaMasterCr(lx * 0.5, ly * 0.5, cH);
				prevCb.at(ux, uy) = EvalChromaMasterCb(static_cast<double>(ux), static_cast<double>(uy), cW);
				prevCr.at(ux, uy) = EvalChromaMasterCr(static_cast<double>(ux), static_cast<double>(uy), cH);
				nextCb.at(ux, uy) = prevCb.at(ux, uy);
				nextCr.at(ux, uy) = prevCr.at(ux, uy);
			}
		}
		const TdV2Plane degCurCb = AddZeroMeanUniformNoise(BoxBlur3x3(curCb, 1), 10.0, 4201u);
		const TdV2Plane degCurCr = AddZeroMeanUniformNoise(BoxBlur3x3(curCr, 1), 10.0, 4202u);

		CellMotionField camMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
		Config cfgCh = MakePreset(Preset::Reference, Mode::On);
		cfgCh.pixelBoundKappa = 2.0;
		cfgCh.chromaReuseLumaWeights = false;

		TdV2ChromaEngine cpuCh(cfgCh);
		ChromaProcessInput cIn;
		cIn.seq = 1u;
		cIn.lumaW = w;
		cIn.lumaH = h;
		cIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
		cIn.codedSubsampling = ChromaSubsampling::Yuv420;
		cIn.gridStatus = ChromaGridStatus::Identified;
		cIn.siting = SitingSpec::Left();
		cIn.receivedCb = degCurCb;
		cIn.receivedCr = degCurCr;
		cIn.hasStepPrior = true;
		cIn.estimatedStepDelta = 10.0;
		cIn.prevPeak.cleanCb = &prevCb;
		cIn.prevPeak.cleanCr = &prevCr;
		cIn.prevPeak.lumaMotion = &camMv;
		cIn.prevPeak.SetCameraHomography(hPrev9, true);
		cIn.nextPeak.cleanCb = &nextCb;
		cIn.nextPeak.cleanCr = &nextCr;
		cIn.nextPeak.lumaMotion = &camMv;
		cIn.nextPeak.SetCameraHomography(hPrev9, true);
		const ChromaProcessResult cpuChRes = cpuCh.ProcessFrame(cIn);

		ArenaGuard agCh(gpu);
		Assert::IsTrue(agCh.arena.Reserve(VpSkeleton::PlanArena(
			TdV2ChromaGpuEngine::ArenaRequestsForConfig(
				gpu, w, h, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfgCh),
			VpSkeleton::Tier::T2)));
		ChromaGpuGuard gCh(gpu, cfgCh);
		TexGuard tRecUv = UploadUvPairTex(gpu, degCurCb, degCurCr);
		TexGuard tPrevUv = UploadUvPairTex(gpu, prevCb, prevCr);
		TexGuard tNextUv = UploadUvPairTex(gpu, nextCb, nextCr);
		TexGuard tCodedDelta = CreateStorableTex(gpu, cW, cH, VpSkeleton::TexFormat::RG32F);
		TexGuard tOutDelivUv = CreateStorableTex(gpu, cW, cH, VpSkeleton::TexFormat::RGBA32F);

		ChromaGpuInput cgi{};
		cgi.seq = 1u;
		cgi.lumaW = w;
		cgi.lumaH = h;
		cgi.deliveredFormat = DeliveredChromaFormat::Yuv420;
		cgi.codedSubsampling = ChromaSubsampling::Yuv420;
		cgi.gridStatus = ChromaGridStatus::Identified;
		cgi.siting = SitingSpec::Left();
		cgi.receivedTex = tRecUv.tex;
		cgi.hasStepPrior = true;
		cgi.estimatedStepDelta = 10.0;
		cgi.prevPeak.cleanUvTex = tPrevUv.tex;
		cgi.prevPeak.lumaMotion = &camMv;
		cgi.prevPeak.cameraHomography = Homography3x3::FromRowMajor9(hPrev9, true);
		cgi.prevPeak.hasCameraHomography = true;
		cgi.nextPeak.cleanUvTex = tNextUv.tex;
		cgi.nextPeak.lumaMotion = &camMv;
		cgi.nextPeak.cameraHomography = Homography3x3::FromRowMajor9(hPrev9, true);
		cgi.nextPeak.hasCameraHomography = true;
		(void)hPrevArr;
		(void)hNextArr;

		ChromaGpuOutput cgo{};
		cgo.outCodedDeltaTex = tCodedDelta.tex;
		cgo.outDeliveredUvTex = tOutDelivUv.tex;
		cgo.readbackCellDiagnostics = true;
		agCh.arena.BeginFrame();
		Assert::IsTrue(gCh.eng.ProcessChromaGpu(gpu, dispatch, cgi, cgo, &agCh.arena));

		TdV2Plane gpuOutCb, gpuOutCr;
		DownloadUvRgbaTex(gpu, tOutDelivUv.tex, gpuOutCb, gpuOutCr);
		const double maxCbDiff = MaxAbsPlaneDiff(cpuChRes.outputCb, gpuOutCb);
		const double maxCrDiff = MaxAbsPlaneDiff(cpuChRes.outputCr, gpuOutCr);
		Assert::IsTrue(maxCbDiff <= 0.15 && maxCrDiff <= 0.15,
			WMsg("Pass 4 Chroma 3x3 Homography CPU vs GPU maxDiff Cb=%.5f Cr=%.5f", maxCbDiff, maxCrDiff).c_str());

		// -----------------------------------------------------------------
		// (4) Exact Persistent VRAM Accounting (Default Live Path without fastObjectMask!):
		// -----------------------------------------------------------------
		Config cfgVram = MakePreset(Preset::RealTime, Mode::On);
		cfgVram.enableBandRingCache = true;
		cfgVram.enableNorm16RealTimeBands = true;
		cfgVram.sourceBits = 10;

		ArenaGuard agVram(gpu);
		Assert::IsTrue(agVram.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(gpu, w, h, cfgVram), VpSkeleton::Tier::T2)));
		LumaGpuGuard gVram(gpu, cfgVram);

		GpuFrameInput giVram{};
		giVram.seq = 1u;
		giVram.w = w;
		giVram.h = h;
		giVram.receivedYTex = tCur.tex;
		giVram.cleanYTex = tCur.tex;
		giVram.hasCleanSplit = true;
		giVram.prevPeak.cleanTex = tPrev.tex;
		giVram.prevPeak.cleanSeq = 10u;
		giVram.prevPeak.motion = &stillMv;
		giVram.nextPeak.cleanTex = tNext.tex;
		giVram.nextPeak.cleanSeq = 11u;
		giVram.nextPeak.motion = &stillMv;
		std::vector<uint8_t> dummyFace(nCells, 0u);
		giVram.faceMask = &dummyFace;

		GpuFrameOutput goVram{};
		goVram.outputYTex = tOutY.tex;
		goVram.outputCleanTex = tOutCl.tex;
		goVram.readbackCellDiagnostics = true;
		agVram.arena.BeginFrame();
		Assert::IsTrue(gVram.eng.ProcessFrameGpu(gpu, dispatch, giVram, goVram, &agVram.arena));

		const VpSkeleton::VramUser vUser = TdV2GpuEngine::MakeVramUserForConfig(
			w, h, DeliveredChromaFormat::Yuv420, ChromaSubsampling::Yuv420, gVram.eng.GetConfig(), false, false);
		const uint64_t estLumaOnly = vUser.levels[1];
		const uint64_t allocLuma = gVram.eng.AllocatedPersistentLumaVramBytes();
		Assert::IsTrue(allocLuma <= estLumaOnly && (estLumaOnly - allocLuma) <= 128u,
			WMsg("Pass 4 Luma persistent VRAM drift: alloc=%.0f est=%.0f",
				static_cast<double>(allocLuma), static_cast<double>(estLumaOnly)).c_str());

		// -----------------------------------------------------------------
		// (5) Band-Ring hasNonFinite Fast-Flag NaN Injection Safety:
		// -----------------------------------------------------------------
		// Frame 2 with clean cached refs -> verify bandRingHits >= 2.
		giVram.seq = 2u;
		giVram.faceMask = nullptr;
		agVram.arena.BeginFrame();
		Assert::IsTrue(gVram.eng.ProcessFrameGpu(gpu, dispatch, giVram, goVram, &agVram.arena));
		Assert::IsTrue(goVram.bandRingHits >= 2u, L"Expected >= 2 bandRing hits on clean frame 2");
		Assert::AreEqual(static_cast<size_t>(0), goVram.nonFiniteCells, L"Clean frame must have 0 nonFiniteCells");

		// Frame 3: inject quiet_NaN inside activeRect of a newly cached reference texture (seq 12),
		// then Frame 4: re-hit that cached NaN reference slot from bandRing_!
		TdV2Plane nanRef = refPrevMixed;
		nanRef.at(20, 20) = std::numeric_limits<double>::quiet_NaN();
		TexGuard tNanRef = UploadR32Tex(gpu, nanRef);

		for (uint64_t stepSeq = 3u; stepSeq <= 4u; ++stepSeq)
		{
			GpuFrameInput giNan = giVram;
			giNan.seq = stepSeq;
			giNan.prevPeak.cleanTex = tNanRef.tex;
			giNan.prevPeak.cleanSeq = 12u; // Cached on stepSeq == 3, ring-hit on stepSeq == 4!
			StandInRegistry nanSi;
			GpuFrameOutput goNan{};
			goNan.outputYTex = tOutY.tex;
			goNan.outputCleanTex = tOutCl.tex;
			goNan.readbackCellDiagnostics = true;
			agVram.arena.BeginFrame();
			Assert::IsTrue(gVram.eng.ProcessFrameGpu(gpu, dispatch, giNan, goNan, &agVram.arena, &nanSi));

			const TdV2Plane nanOut = DownloadR32Tex(gpu, tOutY.tex);
			for (double v : nanOut.v)
				Assert::IsTrue(std::isfinite(v), L"NaN leaked into GPU outputYTex!");
			Assert::IsTrue(goNan.nonFiniteCells > 0u,
				L"bandRing_ hasNonFinite flag must propagate nonFiniteCells > 0 on both miss and ring hit!");
			Assert::IsTrue(nanSi.IsActive(StandInKind::NonFiniteClosure),
				L"NonFiniteClosure stand-in must engage visibly on cached NaN reference!");
		}
	}
} // namespace TdV2Pass4RedNs

TEST_CLASS(TdV2Pass4RedTeamTests)
{
public:
	// =========================================================================
	// 1. Bi-Prediction Sign-Inversion Recovery (C_12 < 0) + Asymmetric Parseval
	//    Deficit + Q3 A2e Prior + Blurrier-Reference Abstention (Zero Smudging!)
	// =========================================================================
	TEST_METHOD(Pass4_BiPredSignInversionRecovery_AndBlurrierRefAbstention)
	{
		using namespace TdV2Pass4RedNs;
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		// (A) Synthetic bi-predicted valley: X = 0.5 * prevPeak + 0.5 * nextPeak + e_own
		//     where prevPeak is a sharp I/P anchor (low error) and nextPeak is a degraded B-ref (softened + noisier),
		//     making C_12 = E[(X - y_1)(X - y_2)] = E[e_0^2] - 0.25 * E[(e_1 - e_2)^2] strongly NEGATIVE!
		const TdV2Plane master = SampleRichMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane prevPeak = AddZeroMeanUniformNoise(master, 2.0, 5001u);
		const TdV2Plane nextPeak = AddZeroMeanUniformNoise(BoxBlur3x3(master, 2), 16.0, 5002u);

		std::mt19937 rng(5003u);
		std::uniform_real_distribution<double> ownErr(-4.5, 4.5);
		TdV2Plane curValley(w, h, 0.0);
		for (size_t i = 0; i < curValley.v.size(); ++i)
			curValley.v[i] = 0.5 * prevPeak.v[i] + 0.5 * nextPeak.v[i] + ownErr(rng);

		// Same-input negative control: prove C_12 < 0 across M and H bands so pre-Pass-4 naive max(0, C_12)
		// EstimateC_A1 collapses identically to 0.0!
		const ActiveRect full = ActiveRect::Full(w, h);
		const ThreeBandPlanes curB = DecomposeActiveBands(curValley, full, nullptr);
		const ThreeBandPlanes prvB = DecomposeActiveBands(prevPeak, full, nullptr);
		const ThreeBandPlanes nxtB = DecomposeActiveBands(nextPeak, full, nullptr);
		double sumC11M = 0.0, sumC22M = 0.0, sumC12M = 0.0;
		for (size_t i = 0; i < curValley.v.size(); ++i)
		{
			const double d1 = curB.M.v[i] - prvB.M.v[i];
			const double d2 = curB.M.v[i] - nxtB.M.v[i];
			sumC11M += d1 * d1;
			sumC22M += d2 * d2;
			sumC12M += d1 * d2;
		}
		const double invN = 1.0 / static_cast<double>(curValley.v.size());
		const double c11M = sumC11M * invN, c22M = sumC22M * invN, c12M = sumC12M * invN;
		Assert::IsTrue(c12M < -1.0, WMsg("Expected strongly negative bi-prediction C_12 on M band, got %.4f", c12M).c_str());
		const double naiveA1 = EstimateC_A1(c12M, c11M, c22M, 0.0, 1.0);
		Assert::AreEqual(0.0, naiveA1, 1e-12, L"Naive max(0, C_12) negative control must collapse to exact 0.0 on C_12 < 0");

		const double uPerpM = EstimateOrthogonalBiPredResidual(c11M, c22M, c12M, 0.0, 1.0);
		// td-H (2026-11-29): U_perp is an M-BAND own variance, so it is compared with the M-band share of e_own, never
		// with the full-band variance (the former bar `> 1.0` compared it with Var(e_own) = 6.75 over ALL bands).
		// (i) Exact projection oracle on this fixture: the U2 split is linear, so e_M = X_M - 0.5 y1_M - 0.5 y2_M and
		//     d1 = e_M + 0.5 D, d2 = e_M - 0.5 D with D = y2_M - y1_M. The minimum over alpha of the raw second moment of
		//     alpha d1 + (1 - alpha) d2 is E[e_M^2] - E[e_M D]^2 / E[D^2] (alpha_hat inside [0, 1] here), an identity.
		// (ii) Analytic: Var(Uniform(a, b)) * ||G(1) - G(2.5)||^2 (engine gains), within 4 sampling sigmas of a variance
		//     estimate over the engine's own M-band N_eff (relative SE sqrt(2 / N_eff)).
		double sumEE = 0.0, sumED = 0.0, sumDD = 0.0;
		for (size_t i = 0; i < curValley.v.size(); ++i)
		{
			const double eM = curB.M.v[i] - 0.5 * prvB.M.v[i] - 0.5 * nxtB.M.v[i];
			const double dM = nxtB.M.v[i] - prvB.M.v[i];
			sumEE += eM * eM;
			sumED += eM * dM;
			sumDD += dM * dM;
		}
		const double projOracleM = sumEE * invN - (sumED * invN) * (sumED * invN) / (sumDD * invN);
		Assert::AreEqual(projOracleM, uPerpM, 1e-9 * projOracleM,
			WMsg("U_perp must equal the projection oracle of the M-band own error: oracle=%.6f got %.6f", projOracleM, uPerpM).c_str());
		const double ownVarFull = (ownErr.b() - ownErr.a()) * (ownErr.b() - ownErr.a()) / 12.0;
		const double analyticOwnM = ownVarFull * ComputeBandWhiteNoiseGains().mid;
		const double relSeM = std::sqrt(2.0 / EffectiveSamplesForBand(1, static_cast<double>(curValley.v.size())));
		Assert::IsTrue(std::fabs(uPerpM - analyticOwnM) <= 4.0 * relSeM * analyticOwnM,
			WMsg("U_perp must recover the analytic M-band own variance %.4f (4-sigma %.4f), got %.4f",
				analyticOwnM, 4.0 * relSeM * analyticOwnM, uPerpM).c_str());
		// Verify zero negative variance under extreme / non-finite / excess-grain inputs:
		Assert::AreEqual(0.0, EstimateOrthogonalBiPredResidual(1.0, 1.0, -1.0, 0.0, 1.0), 1e-12);
		Assert::AreEqual(0.0, EstimateOrthogonalBiPredResidual(2.0, 2.0, 0.5, 100.0, 1.0), 1e-12);
		Assert::AreEqual(0.0, EstimateOrthogonalBiPredResidual(std::numeric_limits<double>::quiet_NaN(), 1.0, -0.5, 0.0, 1.0), 1e-12);

		// Verify Q3 A2e prior handles 40%-active frames (where median == 0) AND <25%-active sparse frames, while staying 0 on all-zero:
		std::vector<double> zeros12(12, 0.0);
		Assert::AreEqual(0.0, ComputeActiveA2ePriorQ3(zeros12), 1e-12, L"All-zero A2e vector must yield exact 0.0");
		std::vector<double> active40Pct = { 0, 0, 0, 0, 0, 0, 4.0, 5.0, 6.0, 8.0 };
		std::vector<double> medCopy = active40Pct;
		const double medNegCtrl = RobustStats::Median(medCopy, RobustStats::MedianRule::MeanOfMiddle);
		// td-H (2026-11-29): the bar follows from the intent, not from one quantile convention (the former `>= 5.0` assumed a
		// nearest-rank Q3; the product's rule averages order statistics 6 and 7 of 10 = 4.5). With 40 % of the samples
		// active, the 75th percentile lies inside the active sub-population, so the prior must sit within the active
		// samples' range [min, max] and strictly above the collapsed median.
		double activeMin = std::numeric_limits<double>::infinity(), activeMax = 0.0;
		for (double v : active40Pct)
		{
			if (v > 0.0)
			{
				activeMin = (std::min)(activeMin, v);
				activeMax = (std::max)(activeMax, v);
			}
		}
		std::vector<double> q3Copy = active40Pct;
		const double q3Prior = ComputeActiveA2ePriorQ3(q3Copy);
		Assert::IsTrue(medNegCtrl <= 2.0 && q3Prior > medNegCtrl && q3Prior >= activeMin && q3Prior <= activeMax,
			WMsg("Q3 A2e prior must avoid median collapse on <50%%-active frames: Q3=%.3f, active range [%.1f, %.1f]",
				q3Prior, activeMin, activeMax).c_str());
		std::vector<double> sparse1Of12(12, 0.0);
		sparse1Of12[5] = 6.0;
		Assert::AreEqual(6.0, ComputeActiveA2ePriorQ3(sparse1Of12), 1e-12, L"Sparse <25%-active frame must fall back to positive active mean");

		// Run full TdV2ReferenceEngine on the C_12 < 0 valley:
		const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.pixelBoundKappa = 2.0;
		TdV2ReferenceEngine eng(cfg);

		FrameProcessInput fIn;
		fIn.seq = 1u;
		fIn.receivedY = curValley;
		fIn.hasCleanSplit = true;
		fIn.cleanY = curValley;
		fIn.hasStepPrior = true;
		fIn.estimatedStepDelta = 12.0;
		fIn.prevPeak.cleanPlane = &prevPeak;
		fIn.prevPeak.motion = &stillMv;
		fIn.nextPeak.cleanPlane = &nextPeak;
		fIn.nextPeak.motion = &stillMv;

		const FrameProcessResult res = eng.ProcessFrame(fIn);
		const double deltaDb = PlanePsnrDeltaDb(master, curValley, res.outputY, 4, 4, w - 4, h - 4);
		Assert::IsTrue(deltaDb >= 1.5,
			WMsg("Pass 4 bi-prediction valley recovery expected >= +1.5 dB vs 0.0 dB naive A1 control, got %+.3f dB", deltaDb).c_str());

		// Asymmetric Parseval deficit must strongly favor sharper prevPeak over blurrier nextPeak on M and H:
		double meanWPrevM = 0.0, meanWNextM = 0.0;
		for (size_t c = 0; c < static_cast<size_t>(cw * ch); ++c)
		{
			meanWPrevM += res.lumaCellWeights[1][0][c];
			meanWNextM += res.lumaCellWeights[1][1][c];
		}
		Assert::IsTrue(meanWPrevM > 2.5 * meanWNextM,
			WMsg("Asymmetric Parseval deficit failed to favor sharper prevPeak: wPrevM=%.4f wNextM=%.4f",
				meanWPrevM / (cw * ch), meanWNextM / (cw * ch)).c_str());

		// (B) Adversarial Blurrier-Reference Abstention Proof (BOTH C_12 < 0 with active frame prior > 0 AND C_12 > 0 shared blur):
		// Top row (cy == 0) has genuine recovery so frame EB prior bandPriorU > 0;
		// Bottom row (cy == 2, y in [32, 48)) has sharp current == master while BOTH prevPeak & nextPeak are blurrier than current!
		TdV2Plane mixCur = master;
		TdV2Plane mixPrev = BoxBlur3x3(master, 2);
		TdV2Plane mixNext = BoxBlur3x3(master, 2);
		std::mt19937 rngB(5010u);
		std::uniform_real_distribution<double> antiD(-3.0, 3.0);
		for (int y = 0; y < h; ++y)
		{
			const int cy = y / cellPx;
			for (int x = 0; x < w; ++x)
			{
				if (cy == 0)
				{
					// Active bi-predicted top row so frame-level bandPriorU > 0!
					mixPrev.at(x, y) = prevPeak.at(x, y);
					mixNext.at(x, y) = nextPeak.at(x, y);
					mixCur.at(x, y) = curValley.at(x, y);
				}
				else
				{
					// Sharp current vs anti-correlated blurrier refs (C_12 < 0 on cy == 1, shared-blur C_12 > 0 on cy == 2)!
					mixCur.at(x, y) = master.at(x, y);
					const double d = (cy == 1) ? antiD(rngB) : 0.0;
					mixPrev.at(x, y) = BoxBlur3x3(master, 2).at(x, y) + d;
					mixNext.at(x, y) = BoxBlur3x3(master, 2).at(x, y) - d;
				}
			}
		}

		// Same-input negative control: naive symmetric 0.5*(mixPrev + mixNext) blend on sharp bottom row [32, 48) severely smudges detail!
		TdV2Plane naiveSmudge = mixCur;
		for (int y = 32; y < h; ++y)
			for (int x = 0; x < w; ++x)
				naiveSmudge.at(x, y) = 0.5 * (mixPrev.at(x, y) + mixNext.at(x, y));
		const double mseNaiveSmudge = PlaneMseRegion(master, naiveSmudge, 4, 34, w - 4, h - 2);
		Assert::IsTrue(mseNaiveSmudge > 25.0,
			WMsg("Negative control sanity failed: blurry refs should have high MSE=%.3f vs sharp master", mseNaiveSmudge).c_str());

		FrameProcessInput fBlur = fIn;
		fBlur.seq = 2u;
		fBlur.receivedY = mixCur;
		fBlur.cleanY = mixCur;
		fBlur.prevPeak.cleanPlane = &mixPrev;
		fBlur.nextPeak.cleanPlane = &mixNext;
		TdV2ReferenceEngine engBlur(cfg);
		const FrameProcessResult resBlur = engBlur.ProcessFrame(fBlur);

		const double mseBlurOut = PlaneMseRegion(master, resBlur.outputY, 4, 34, w - 4, h - 2);
		Assert::IsTrue(mseBlurOut <= 0.05,
			WMsg("Pass 4 smudged sharp current frame when refs were blurrier (mseOut=%.5f vs 0.000 input, naive=%.2f)!",
				mseBlurOut, mseNaiveSmudge).c_str());
		for (int cx = 0; cx < cw; ++cx)
		{
			const size_t cBot = static_cast<size_t>(2 * cw + cx);
			Assert::AreEqual(0.0, resBlur.lumaCellWeights[1][0][cBot], 1e-5, L"Blurrier ref must get exact 0 M-band weight");
			Assert::AreEqual(0.0, resBlur.lumaCellWeights[2][0][cBot], 1e-5, L"Blurrier ref must get exact 0 H-band weight");
		}

		// (C) Standalone Chroma (chromaReuseLumaWeights = false) Bi-Prediction Recovery:
		const int cW = w / 2, cH = h / 2;
		TdV2Plane mCb(cW, cH, 0.0), mCr(cW, cH, 0.0);
		for (int uy = 0; uy < cH; ++uy)
		{
			for (int ux = 0; ux < cW; ++ux)
			{
				mCb.at(ux, uy) = EvalChromaMasterCb(static_cast<double>(ux), static_cast<double>(uy), cW);
				mCr.at(ux, uy) = EvalChromaMasterCr(static_cast<double>(ux), static_cast<double>(uy), cH);
			}
		}
		const TdV2Plane pCb = AddZeroMeanUniformNoise(mCb, 1.5, 5021u);
		const TdV2Plane pCr = AddZeroMeanUniformNoise(mCr, 1.5, 5022u);
		const TdV2Plane nCb = AddZeroMeanUniformNoise(BoxBlur3x3(mCb, 2), 14.0, 5023u);
		const TdV2Plane nCr = AddZeroMeanUniformNoise(BoxBlur3x3(mCr, 2), 14.0, 5024u);
		TdV2Plane vCb(cW, cH, 0.0), vCr(cW, cH, 0.0);
		for (size_t i = 0; i < vCb.v.size(); ++i)
		{
			vCb.v[i] = 0.5 * pCb.v[i] + 0.5 * nCb.v[i] + ownErr(rng);
			vCr.v[i] = 0.5 * pCr.v[i] + 0.5 * nCr.v[i] + ownErr(rng);
		}

		Config cfgCh = cfg;
		cfgCh.chromaReuseLumaWeights = false;
		TdV2ChromaEngine chEng(cfgCh);
		ChromaProcessInput cIn;
		cIn.seq = 1u;
		cIn.lumaW = w;
		cIn.lumaH = h;
		cIn.deliveredFormat = DeliveredChromaFormat::Yuv420;
		cIn.codedSubsampling = ChromaSubsampling::Yuv420;
		cIn.gridStatus = ChromaGridStatus::Identified;
		cIn.receivedCb = vCb;
		cIn.receivedCr = vCr;
		// td-H (2026-11-29): declare the same grain-free split as the luma half (fIn.hasCleanSplit, cleanY = receivedY).
		// Without a split or a grain prior the chroma engine's blind H-innovation grain estimate reads the valley's own
		// white error as grain and, grain-faithful by design, cuts the M/H weights through the grain-leak budget.
		cIn.hasCleanSplit = true;
		cIn.cleanCb = vCb;
		cIn.cleanCr = vCr;
		cIn.hasStepPrior = true;
		cIn.estimatedStepDelta = 12.0;
		cIn.prevPeak.cleanCb = &pCb;
		cIn.prevPeak.cleanCr = &pCr;
		cIn.prevPeak.lumaMotion = &stillMv;
		cIn.nextPeak.cleanCb = &nCb;
		cIn.nextPeak.cleanCr = &nCr;
		cIn.nextPeak.lumaMotion = &stillMv;
		const ChromaProcessResult chRes = chEng.ProcessFrame(cIn);
		const double chGainDb = PlanePsnrDeltaDb(mCb, vCb, chRes.outputCb, 2, 2, cW - 2, cH - 2);
		// td-H (2026-11-29): oracle-referenced bar instead of a fixed +1.0 dB. The equal-weight bi-prediction estimate
		// 0.5 * (prev + next) removes e_own exactly (it is the alpha = 0.5 point U_perp's projection targets); the
		// product must recover at least as much as that oracle on the same valley.
		TdV2Plane equalWeightCb = vCb;
		for (size_t i = 0; i < equalWeightCb.v.size(); ++i)
			equalWeightCb.v[i] = 0.5 * (pCb.v[i] + nCb.v[i]);
		const double chOracleDb = PlanePsnrDeltaDb(mCb, vCb, equalWeightCb, 2, 2, cW - 2, cH - 2);
		Assert::IsTrue(chOracleDb > 0.0 && chGainDb >= chOracleDb,
			WMsg("Standalone Chroma (chromaReuseLumaWeights=false) must recover the bi-predicted C_12 < 0 valley at least as well as the equal-weight oracle: got %+.3f dB, oracle %+.3f dB",
				chGainDb, chOracleDb).c_str());
	}

	// =========================================================================
	// 2. Continuum Motion Gate: Slow Talking Head (0.5 px/f over 4-frame span,
	//    Zero 16-px Moat Halo) vs Fast Mover (3.0 px/f Trajectory Dilation,
	//    Clean Side Background) + C^1 Monotonicity + fastObjectMask Hook
	// =========================================================================
	TEST_METHOD(Pass4_ContinuumMotion_SlowTalkingHeadVsFastMover_AndC1Monotonicity)
	{
		using namespace TdV2Pass4RedNs;
		constexpr int cw = 7, ch = 5, cellPx = kCanonicalBlockPx;

		// (A) Slow talking head: 0.5 px/frame over frameSpan = 4 (total displacement = 2.0 px) in center cell (3, 2),
		//     surrounded by still background.
		CellMotionField slowHeadMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		const size_t headIdx = static_cast<size_t>(2 * cw + 3);
		slowHeadMf.cls[headIdx] = RegionMotionClass::Object;
		slowHeadMf.vx[headIdx] = 2.0; // 2.0 px over 4 frames = 0.5 px/frame!

		const MotionGateResult gateSpan4 = EvaluateCameraRelativeMotionGate(
			slowHeadMf, nullptr, true, /*frameSpan=*/4, nullptr, /*enableTrajectoryDilation=*/true, cellPx);
		const MotionGateResult gateSignedNeg4 = EvaluateCameraRelativeMotionGate(
			slowHeadMf, nullptr, true, /*frameSpan=*/-4, nullptr, /*enableTrajectoryDilation=*/true, cellPx);
		// Same-input negative control: pre-Pass-4 unnormalized displacement (frameSpan = 1 -> treats 2.0 px as 2.0 px/f!)
		const MotionGateResult gateUnnormNegCtrl = EvaluateCameraRelativeMotionGate(
			slowHeadMf, nullptr, true, /*frameSpan=*/1, nullptr, /*enableTrajectoryDilation=*/false, cellPx);

		Assert::AreEqual(0.0, gateUnnormNegCtrl.gateMH[headIdx], 1e-12,
			L"Unnormalized negative control must collapse slow 4-frame head to 0.0");
		Assert::IsTrue(gateSpan4.gateMH[headIdx] > 0.85,
			WMsg("Slow talking head (0.5 px/f over span 4) must keep smooth blend > 0.85, got %.4f", gateSpan4.gateMH[headIdx]).c_str());
		Assert::AreEqual(gateSpan4.gateMH[headIdx], gateSignedNeg4.gateMH[headIdx], 1e-12,
			L"Signed frameSpan = -4 must match +4 identically");

		// Verify ZERO 16-px unblended moat halo around the slow talking head across ALL 8 surrounding cells!
		for (int dy = -1; dy <= 1; ++dy)
		{
			for (int dx = -1; dx <= 1; ++dx)
			{
				if (dx == 0 && dy == 0) continue;
				const size_t nIdx = static_cast<size_t>((2 + dy) * cw + (3 + dx));
				Assert::IsTrue(gateSpan4.gateMH[nIdx] > 0.90,
					WMsg("16-px moat halo detected around slow talking head at offset (%.0f, %.0f): gateMH=%.4f",
						static_cast<double>(dx), static_cast<double>(dy), gateSpan4.gateMH[nIdx]).c_str());
				// Contrast with isotropic unnormalized negative control creating a dead moat (0.0) in all 8 neighbors:
				Assert::AreEqual(0.0, gateUnnormNegCtrl.gateMH[nIdx], 1e-12);
			}
		}

		// (B) Fast mover (3.0 px/f along +X at center cell (3, 2)):
		//     - Hard-drops to 0.0 on the mover itself
		//     - Dilates along +/- v_rel trajectory ((2, 2) and (4, 2))
		//     - Leaves perpendicular clean background ((3, 1) and (3, 3), dPerp = 1.0 > 0.75) 100% untouched (1.0)!
		CellMotionField fastMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		fastMf.cls[headIdx] = RegionMotionClass::Object;
		fastMf.vx[headIdx] = 3.0;

		const MotionGateResult fastTraj = EvaluateCameraRelativeMotionGate(
			fastMf, nullptr, true, /*frameSpan=*/1, nullptr, /*enableTrajectoryDilation=*/true, cellPx);
		// Same-input negative control: isotropic dilation wipes clean perpendicular side background to 0.0!
		const MotionGateResult fastIsoNegCtrl = EvaluateCameraRelativeMotionGate(
			fastMf, nullptr, true, /*frameSpan=*/1, nullptr, /*enableTrajectoryDilation=*/false, cellPx);

		Assert::AreEqual(0.0, fastTraj.gateL[headIdx], 1e-12, L"Fast mover (3 px/f) L gate must hard-drop to 0.0");
		Assert::AreEqual(0.0, fastTraj.gateMH[headIdx], 1e-12, L"Fast mover (3 px/f) M gate must hard-drop to 0.0");
		Assert::AreEqual(0.0, fastTraj.gateH[headIdx], 1e-12, L"Fast mover (3 px/f) H gate must hard-drop to 0.0");

		const size_t trailIdx = static_cast<size_t>(2 * cw + 2);
		const size_t leadIdx = static_cast<size_t>(2 * cw + 4);
		const size_t perpTopIdx = static_cast<size_t>(1 * cw + 3);
		const size_t perpBotIdx = static_cast<size_t>(3 * cw + 3);
		Assert::IsTrue(fastTraj.gateMH[trailIdx] < 0.35 && fastTraj.gateMH[leadIdx] < 0.35,
			L"Fast mover must dilate protective gate along +/- v_rel trajectory");
		Assert::AreEqual(1.0, fastTraj.gateMH[perpTopIdx], 1e-12, L"Perpendicular side background must stay 1.0 (zero side halo)");
		Assert::AreEqual(1.0, fastTraj.gateMH[perpBotIdx], 1e-12, L"Perpendicular side background must stay 1.0 (zero side halo)");
		Assert::AreEqual(0.0, fastIsoNegCtrl.gateMH[perpTopIdx], 1e-12, L"Isotropic negative control wipes side background to 0.0");

		// Verify continuous C^1 floating-point reach (NO integer ceil() jump around 16.0 px = 1.0 cell!):
		CellMotionField mfSub16 = fastMf, mfSup16 = fastMf;
		mfSub16.vx[headIdx] = 15.9; // 0.99375 cells over frameSpan = 8 (~1.99 px/f)
		mfSup16.vx[headIdx] = 16.1; // 1.00625 cells over frameSpan = 8 (~2.01 px/f)
		const MotionGateResult gSub16 = EvaluateCameraRelativeMotionGate(mfSub16, nullptr, true, 8, nullptr, true, cellPx);
		const MotionGateResult gSup16 = EvaluateCameraRelativeMotionGate(mfSup16, nullptr, true, 8, nullptr, true, cellPx);
		Assert::IsTrue(std::fabs(gSub16.gateMH[leadIdx] - gSup16.gateMH[leadIdx]) < 0.03,
			WMsg("Discontinuous ceil() jump detected across 16-px boundary: %.4f vs %.4f",
				gSub16.gateMH[leadIdx], gSup16.gateMH[leadIdx]).c_str());

		// (C) C^1 monotonicity across fbErrorPx [0.25 -> 1.0 px] and speed [0.25 -> 1.0 px/f for H, 0.25 -> 2.0 px/f for L/M]:
		const double fbGrid[] = { 0.0, 0.25, 0.40, 0.60, 0.80, 1.0, 1.4 };
		double prevFbG = 1.0;
		for (int i = 0; i < 7; ++i)
		{
			CellMotionField mfFb = CellMotionField::Uniform(3, 3, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			mfFb.fbErrorPx.assign(9u, fbGrid[i]);
			const MotionGateResult gr = EvaluateCameraRelativeMotionGate(mfFb, nullptr, true, 1, nullptr, true, cellPx);
			const double g = gr.gateMH[4];
			if (fbGrid[i] <= kStillObjectSpeedPx)
				Assert::AreEqual(1.0, g, 1e-12);
			else if (fbGrid[i] >= kHardFbOcclusionPx)
				Assert::AreEqual(0.0, g, 1e-12);
			else
				Assert::IsTrue(g < prevFbG && g > 0.0, L"fbErrorPx ramp must be strictly decreasing on (0.25, 1.0)");
			prevFbG = g;
		}

		const double spdGrid[] = { 0.0, 0.25, 0.50, 0.75, 1.0, 1.5, 2.0 };
		double prevLM = 1.0, prevH = 1.0;
		for (int i = 0; i < 7; ++i)
		{
			CellMotionField mfSpd = CellMotionField::Uniform(3, 3, spdGrid[i], 0.0, 0.0, 0.0, RegionMotionClass::Object);
			const MotionGateResult gr = EvaluateCameraRelativeMotionGate(mfSpd, nullptr, true, 1, nullptr, true, cellPx);
			const double gLM = gr.gateMH[4];
			const double gH = gr.gateH[4];
			if (spdGrid[i] <= kStillObjectSpeedPx)
			{
				Assert::AreEqual(1.0, gLM, 1e-12);
				Assert::AreEqual(1.0, gH, 1e-12);
			}
			else if (spdGrid[i] >= kFastFineCutoffPx && spdGrid[i] < kFastObjectCutoffPx)
			{
				Assert::AreEqual(0.0, gH, 1e-12, L"Fine band H must reach exact 0.0 at >= 1.0 px/f");
				Assert::IsTrue(gLM > 0.0 && gLM < prevLM, L"L/M must remain positive in [1.0, 2.0) px/f");
			}
			else if (spdGrid[i] >= kFastObjectCutoffPx)
			{
				Assert::AreEqual(0.0, gLM, 1e-12, L"L/M must reach exact 0.0 at >= 2.0 px/f");
				Assert::AreEqual(0.0, gH, 1e-12);
			}
			else
			{
				Assert::IsTrue(gH < prevH && gLM < prevLM && gH < gLM, L"H must taper steeper than L/M");
			}
			prevLM = gLM;
			prevH = gH;
		}
	}

	// =========================================================================
	// 3. skipFineBandInBokeh (Default true: W_H == 0 in Full Bokeh While L+M
	//    Still Repair Smooth Bokeh Banding, vs false Toggle) + quantMidRmsBound
	// =========================================================================
	TEST_METHOD(Pass4_SkipFineBandInBokeh_AndQuantMidRmsBound)
	{
		using namespace TdV2Pass4RedNs;
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const size_t nCells = static_cast<size_t>(cw * ch);

		// Smooth optical bokeh gradient with medium-scale curved falloff + fine-band quantization noise on valley:
		TdV2Plane bokehMaster(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double smoothRamp = 280.0 + 4.5 * x + 2.5 * y + 55.0 * std::sin(0.28 * x) * std::cos(0.24 * y);
				bokehMaster.at(x, y) = smoothRamp;
			}
		}
		const TdV2Plane bokehPrev = AddZeroMeanUniformNoise(bokehMaster, 1.5, 6001u);
		const TdV2Plane bokehNext = AddZeroMeanUniformNoise(bokehMaster, 1.5, 6002u);
		// Valley suffers heavy staircase quantization banding (step = 16 codes) + fine quantization chatter:
		TdV2Plane bokehValley(w, h, 0.0);
		std::mt19937 rng(6003u);
		std::uniform_real_distribution<double> fineChatter(-3.5, 3.5);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double q = 16.0 * std::round(bokehMaster.at(x, y) / 16.0);
				bokehValley.at(x, y) = q + fineChatter(rng);
			}
		}

		const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		std::vector<double> fullBokehFocus(nCells, 0.05); // Deep optical bokeh (<= 0.15 -> bokehHGate == 0.0)

		Config cfgSkipOn = MakePreset(Preset::Reference, Mode::On);
		cfgSkipOn.pixelBoundKappa = 2.5;
		cfgSkipOn.skipFineBandInBokeh = true;

		Config cfgSkipOff = cfgSkipOn;
		cfgSkipOff.skipFineBandInBokeh = false; // Toggle control on exact same inputs!

		FrameProcessInput fIn;
		fIn.seq = 1u;
		fIn.receivedY = bokehValley;
		fIn.hasCleanSplit = true;
		fIn.cleanY = bokehValley;
		fIn.hasStepPrior = true;
		fIn.estimatedStepDelta = 16.0;
		fIn.p11FocusConfidence = &fullBokehFocus;
		fIn.prevPeak.cleanPlane = &bokehPrev;
		fIn.prevPeak.motion = &stillMv;
		fIn.prevPeak.focusConfidence = &fullBokehFocus;
		fIn.nextPeak.cleanPlane = &bokehNext;
		fIn.nextPeak.motion = &stillMv;
		fIn.nextPeak.focusConfidence = &fullBokehFocus;

		TdV2ReferenceEngine engOn(cfgSkipOn), engOff(cfgSkipOff);
		const FrameProcessResult resOn = engOn.ProcessFrame(fIn);
		const FrameProcessResult resOff = engOff.ProcessFrame(fIn);

		double maxWhOn = 0.0, meanWlOn = 0.0, meanWmOn = 0.0, meanWhOff = 0.0;
		for (size_t c = 0; c < nCells; ++c)
		{
			for (int k = 0; k < 2; ++k)
			{
				maxWhOn = (std::max)(maxWhOn, resOn.lumaCellWeights[2][k][c]);
				meanWlOn += resOn.lumaCellWeights[0][k][c];
				meanWmOn += resOn.lumaCellWeights[1][k][c];
				meanWhOff += resOff.lumaCellWeights[2][k][c];
			}
		}
		Assert::AreEqual(0.0, maxWhOn, 1e-12, L"skipFineBandInBokeh=true must force exact W_H == 0 in full bokeh");
		Assert::AreEqual(static_cast<size_t>(0), resOn.guardViolationCells,
			L"skipFineBandInBokeh=true must not trigger Layer-4 fine add-back on full bokeh cells");
		Assert::IsTrue(meanWlOn / nCells > 0.35 && meanWmOn / nCells > 0.25,
			WMsg("L and M bands must remain active to repair smooth bokeh banding: sumWL=%.3f sumWM=%.3f",
				meanWlOn / nCells, meanWmOn / nCells).c_str());
		Assert::IsTrue(meanWhOff / nCells > 0.35,
			WMsg("Toggle control skipFineBandInBokeh=false must allow positive W_H=%.3f on same input",
				meanWhOff / nCells).c_str());

		const double debandGainDb = PlanePsnrDeltaDb(bokehMaster, bokehValley, resOn.outputY, 4, 4, w - 4, h - 4);
		// td-H (2026-11-29): oracle-referenced bar. With W_H == 0 the output keeps the valley's H band, so no L+M method can
		// beat the omniscient L+M oracle: the master's L and M substituted into the valley through the engine's own U2 split
		// (H holds ~94 % of this valley's error energy, so the former fixed +1.5 dB bar was above the oracle). The bar is the
		// midpoint between the L-only and the L+M oracles: the product must sit nearer the L+M oracle than the L-only one,
		// so an L-only bokeh path fails it.
		const ThreeBandPlanes masterB = DecomposeActiveBands(bokehMaster, ActiveRect::Full(w, h), nullptr);
		const ThreeBandPlanes valleyB = DecomposeActiveBands(bokehValley, ActiveRect::Full(w, h), nullptr);
		TdV2Plane oracleLM = bokehValley, oracleL = bokehValley;
		for (size_t i = 0; i < oracleLM.v.size(); ++i)
		{
			oracleLM.v[i] = masterB.L.v[i] + masterB.M.v[i] + valleyB.H.v[i];
			oracleL.v[i] = masterB.L.v[i] + valleyB.M.v[i] + valleyB.H.v[i];
		}
		const double oracleLmDb = PlanePsnrDeltaDb(bokehMaster, bokehValley, oracleLM, 4, 4, w - 4, h - 4);
		const double oracleLDb = PlanePsnrDeltaDb(bokehMaster, bokehValley, oracleL, 4, 4, w - 4, h - 4);
		Assert::IsTrue(oracleLmDb > oracleLDb && oracleLDb >= 0.0,
			WMsg("Oracle sanity: L+M oracle %+.3f dB must exceed the L-only oracle %+.3f dB", oracleLmDb, oracleLDb).c_str());
		const double lmBarDb = 0.5 * (oracleLDb + oracleLmDb);
		Assert::IsTrue(debandGainDb >= lmBarDb,
			WMsg("L+M bands must repair bokeh banding nearer the L+M oracle than the L-only oracle while W_H==0: got %+.3f dB, bar %+.3f dB, oracle %+.3f dB",
				debandGainDb, lmBarDb, oracleLmDb).c_str());

		// Verify Stage A4-1 quantMidRmsBound: mild B-frame quantization softening (within 3-sigma M-band step RMS)
		// must NOT trigger false rack-focus veto, whereas genuine optical rack-focus blur DOES trigger focusChange!
		const TdV2Plane sharpScene = SampleRichMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane mildQuantSoft = BoxBlur3x3(sharpScene, 1);
		const ActiveRect full = ActiveRect::Full(w, h);
		const ThreeBandPlanes sharpBands = DecomposeActiveBands(sharpScene, full, nullptr);
		const ThreeBandPlanes quantSoftBands = DecomposeActiveBands(mildQuantSoft, full, nullptr);
		const std::vector<ThreeBandPlanes> refVec = { sharpBands };
		// td-H (2026-11-29): the genuine rack-focus fixture must exceed the detector's design threshold. The detector fires
		// on a focus-ratio drop > F(0) - F(kSigmaBase), the analytic drop of an ISOLATED edge defocused to sigma = kSigmaBase.
		// The former fixture (rich texture, 6 x BoxBlur3x3 = sigma sqrt(3) = 1.73 px < kSigmaBase) was below that design.
		// Fixture: one isolated step edge, blurred by the fewest 3x3 binomial passes whose Gaussian sigma sqrt(n / 2)
		// exceeds kSigmaBase.
		TdV2Plane isolatedEdge(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				isolatedEdge.at(x, y) = (x < 3 * w / 8) ? 200.0 : 800.0;
		const int rackPasses = static_cast<int>(std::floor(2.0 * VpUnit::BandFromBase::kSigmaBase * VpUnit::BandFromBase::kSigmaBase)) + 1;
		Assert::IsTrue(std::sqrt(0.5 * rackPasses) > VpUnit::BandFromBase::kSigmaBase, L"Rack-focus fixture must exceed kSigmaBase");
		const std::vector<ThreeBandPlanes> edgeRefVec = { DecomposeActiveBands(isolatedEdge, full, nullptr) };
		const ThreeBandPlanes rackBlurBands = DecomposeActiveBands(BoxBlur3x3(isolatedEdge, rackPasses), full, nullptr);

		const double largeStepTotalVar = (48.0 * 48.0) / 12.0; // Covers mild 1-pass quantization softening
		const std::vector<FocusCellInfo> focQuant = EvaluateFocusGuardStandIn(
			quantSoftBands, refVec, full, cw, ch, cellPx, 10, largeStepTotalVar, nullptr, nullptr);
		const std::vector<FocusCellInfo> focRack = EvaluateFocusGuardStandIn(
			rackBlurBands, edgeRefVec, full, cw, ch, cellPx, 10, (2.0 * 2.0) / 12.0, nullptr, nullptr);

		size_t quantVetoes = 0, rackVetoes = 0;
		for (size_t i = 0; i < nCells; ++i)
		{
			if (focQuant[i].focusChange) ++quantVetoes;
			if (focRack[i].focusChange) ++rackVetoes;
		}
		Assert::AreEqual(static_cast<size_t>(0), quantVetoes, L"quantMidRmsBound must prevent false rack-focus vetoes under quantization blur");
		Assert::IsTrue(rackVetoes > 0u, L"Genuine optical rack-focus blur must still trigger focusChange veto");
		// The vetoed cells must be the ones whose focus drop clears the detector's own analytic edge threshold.
		const double fShiftDelta = AnalyticalEdgeFocusRatio(0.0) - AnalyticalEdgeFocusRatio(VpUnit::BandFromBase::kSigmaBase);
		for (size_t i = 0; i < nCells; ++i)
		{
			if (focRack[i].focusChange)
				Assert::IsTrue(focRack[i].refFDebiased[0] - focRack[i].curFDebiased > fShiftDelta,
					WMsg("Rack-focus veto must clear F(0) - F(kSigmaBase) = %.4f, cell drop %.4f",
						fShiftDelta, focRack[i].refFDebiased[0] - focRack[i].curFDebiased).c_str());
		}
	}

	// =========================================================================
	// 4. P10g Quant-Floor: 0.01-Code Clean Dust Preserves Full M/H Weights
	//    While Genuine Film Grain Preserves >= 0.98 Own-Grain Fine RMS
	// =========================================================================
	TEST_METHOD(Pass4_P10gQuantFloor_CleanDustPreservesMH_WhileRealGrainRetained98Pct)
	{
		using namespace TdV2Pass4RedNs;
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const size_t nCells = static_cast<size_t>(cw * ch);

		const TdV2Plane master = SampleRichMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane prevPeak = AddZeroMeanUniformNoise(master, 2.0, 7001u);
		const TdV2Plane nextPeak = AddZeroMeanUniformNoise(master, 2.0, 7002u);
		const TdV2Plane cleanValley = AddZeroMeanUniformNoise(BoxBlur3x3(master, 1), 12.0, 7003u);
		const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.pixelBoundKappa = 2.0;

		FrameProcessInput fZero;
		fZero.seq = 1u;
		fZero.receivedY = cleanValley;
		fZero.hasCleanSplit = true;
		fZero.cleanY = cleanValley;
		fZero.retainedGrainVar.assign(nCells, 0.0);
		fZero.hasStepPrior = true;
		fZero.estimatedStepDelta = 12.0;
		fZero.prevPeak.cleanPlane = &prevPeak;
		fZero.prevPeak.motion = &stillMv;
		fZero.nextPeak.cleanPlane = &nextPeak;
		fZero.nextPeak.motion = &stillMv;

		// Same input with 0.01-code quantization dust (retainedGrainVar = 1e-4 << 2 * baseQuantVar = 2/12):
		FrameProcessInput fDust = fZero;
		fDust.retainedGrainVar.assign(nCells, 1e-4);

		TdV2ReferenceEngine engZero(cfg), engDust(cfg);
		const FrameProcessResult resZero = engZero.ProcessFrame(fZero);
		const FrameProcessResult resDust = engDust.ProcessFrame(fDust);

		for (size_t c = 0; c < nCells; ++c)
		{
			for (int k = 0; k < 2; ++k)
			{
				Assert::AreEqual(resZero.lumaCellWeights[1][k][c], resDust.lumaCellWeights[1][k][c], 1e-12,
					L"0.01-code dust must NOT amputate M-band weights below 2*baseQuantVar SNR floor");
				Assert::AreEqual(resZero.lumaCellWeights[2][k][c], resDust.lumaCellWeights[2][k][c], 1e-12,
					L"0.01-code dust must NOT amputate H-band weights below 2*baseQuantVar SNR floor");
			}
			Assert::IsTrue(resDust.lumaCellWeights[2][0][c] + resDust.lumaCellWeights[2][1][c] > 0.40,
				L"Clean frame with 0.01-code dust must retain strong active H-band recovery");
		}

		// (B) Genuine Film Grain (sigma = 3.5 codes -> var = 12.25 >> 4 * baseQuantVar):
		//     Prove own film grain fine-band RMS is preserved >= 0.98, whereas naive raw-frame blend
		//     negative control (averaging 2 independent grainy peaks without Layer 1/3/4) wipes grain < 0.75!
		std::mt19937 rngG(7010u);
		std::normal_distribution<double> grainDist(0.0, 3.5);
		TdV2Plane ownGrain(w, h, 0.0), prevGrain(w, h, 0.0), nextGrain(w, h, 0.0), leakGrain(w, h, 0.0);
		for (size_t i = 0; i < ownGrain.v.size(); ++i)
		{
			ownGrain.v[i] = grainDist(rngG);
			prevGrain.v[i] = grainDist(rngG);
			nextGrain.v[i] = grainDist(rngG);
			leakGrain.v[i] = 0.35 * ownGrain.v[i] + 0.25 * grainDist(rngG); // ~18% variance leak into cleanY
		}
		TdV2Plane recGrainy = cleanValley;
		TdV2Plane cleanWithLeak = cleanValley;
		TdV2Plane prevRaw = prevPeak, nextRaw = nextPeak;
		for (size_t i = 0; i < recGrainy.v.size(); ++i)
		{
			recGrainy.v[i] += ownGrain.v[i];
			cleanWithLeak.v[i] += leakGrain.v[i];
			prevRaw.v[i] += prevGrain.v[i];
			nextRaw.v[i] += nextGrain.v[i];
		}

		FrameProcessInput fGrain = fZero;
		fGrain.receivedY = recGrainy;
		fGrain.cleanY = cleanWithLeak;
		fGrain.hasCleanSplit = true;
		fGrain.retainedGrainVar.assign(nCells, 0.18 * 12.25);

		TdV2ReferenceEngine engGrain(cfg);
		const FrameProcessResult resGrain = engGrain.ProcessFrame(fGrain);

		// td-H (2026-11-29): consistent negative control and a grain-specific retention metric.
		// The former control averaged the BLURRED valley with UNBLURRED raw references, whose own master detail raised the
		// H band (1.462) instead of wiping grain. The consistent control averages the same base with three independent
		// grain fields: naive = cleanValley + (g_own + g_prev + g_next) / 3.
		TdV2Plane naiveGrainWipe(w, h, 0.0), naiveGrainOnly(w, h, 0.0);
		for (size_t i = 0; i < naiveGrainWipe.v.size(); ++i)
		{
			naiveGrainOnly.v[i] = (ownGrain.v[i] + prevGrain.v[i] + nextGrain.v[i]) / 3.0;
			naiveGrainWipe.v[i] = cleanValley.v[i] + naiveGrainOnly.v[i];
		}

		const ActiveRect full = ActiveRect::Full(w, h);
		const TdV2Plane hRec = DecomposeActiveBands(recGrainy, full, nullptr).H;
		const TdV2Plane hOut = DecomposeActiveBands(resGrain.outputY, full, nullptr).H;
		const TdV2Plane hNaive = DecomposeActiveBands(naiveGrainWipe, full, nullptr).H;
		const TdV2Plane hBase = DecomposeActiveBands(cleanValley, full, nullptr).H;
		const TdV2Plane hOwnG = DecomposeActiveBands(ownGrain, full, nullptr).H;
		const TdV2Plane hNaiveG = DecomposeActiveBands(naiveGrainOnly, full, nullptr).H;

		double varRecH = 0.0, varOutH = 0.0, varNaiveH = 0.0, eBaseH = 0.0, eOwnGH = 0.0, eNaiveGH = 0.0;
		double covOutG = 0.0, covRecG = 0.0, covNaiveG = 0.0;
		for (size_t i = 0; i < hRec.v.size(); ++i)
		{
			varRecH += hRec.v[i] * hRec.v[i];
			varOutH += hOut.v[i] * hOut.v[i];
			varNaiveH += hNaive.v[i] * hNaive.v[i];
			eBaseH += hBase.v[i] * hBase.v[i];
			eOwnGH += hOwnG.v[i] * hOwnG.v[i];
			eNaiveGH += hNaiveG.v[i] * hNaiveG.v[i];
			covOutG += hOut.v[i] * hOwnG.v[i];
			covRecG += hRec.v[i] * hOwnG.v[i];
			covNaiveG += hNaive.v[i] * hOwnG.v[i];
		}
		// Sampling scale: the engine's own fine-band effective sample count over the frame.
		const double nEffH = EffectiveSamplesForBand(2, static_cast<double>(hRec.v.size()));
		const double relSeVarH = std::sqrt(2.0 / nEffH);

		// (1) Grain-only control: averaging three independent equal-variance grains keeps 1/sqrt(3) of the grain RMS.
		const double grainOnlyRet = std::sqrt(eNaiveGH / eOwnGH);
		const double kInvSqrt3 = 1.0 / std::sqrt(3.0);
		Assert::IsTrue(std::fabs(grainOnlyRet - kInvSqrt3) <= 4.0 * relSeVarH * kInvSqrt3,
			WMsg("Negative control: naive 3-frame average must keep 1/sqrt(3) = %.3f of the grain RMS (4-sigma %.3f), got %.3f",
				kInvSqrt3, 4.0 * relSeVarH * kInvSqrt3, grainOnlyRet).c_str());

		// (2) Total-H control: with base H energy B and own-grain H energy G (independent), the naive average keeps
		//     sqrt((B + G / 3) / (B + G)) of the total H RMS, which must lie below the 0.98 bar the product is held to.
		const double rmsRetNaive = std::sqrt(varNaiveH / varRecH);
		const double rmsRetNaivePred = std::sqrt((eBaseH + eOwnGH / 3.0) / (eBaseH + eOwnGH));
		Assert::IsTrue(std::fabs(rmsRetNaive - rmsRetNaivePred) <= 4.0 * relSeVarH * rmsRetNaivePred &&
		               rmsRetNaivePred < 0.98 && rmsRetNaive < 0.98,
			WMsg("Negative control: naive total-H retention %.4f must match sqrt((B + G/3)/(B + G)) = %.4f and stay below 0.98",
				rmsRetNaive, rmsRetNaivePred).c_str());

		// (3) Own-grain projection retention Cov(H(out), H(g_own)) / Cov(H(rec), H(g_own)): texture-immune (scene detail the
		//     references restore is uncorrelated with g_own), so it measures the frame's OWN grain kept, which is what the
		//     0.98 bar (refs/111 s7.3, RMS within 2 %) is about. Total-H retention alone is swamped by restored detail.
		//     Naive control: E[proj] = 1/3; its 4-sigma band comes from the sampling of the base and the two foreign grains
		//     against g_own: SD = sqrt(((4/9) B / G + 2/9) / N_eff,H).
		const double projRetPass4 = covOutG / covRecG;
		const double projRetNaive = covNaiveG / covRecG;
		const double projNaiveSd = std::sqrt(((4.0 / 9.0) * eBaseH / eOwnGH + 2.0 / 9.0) / nEffH);
		Assert::IsTrue(std::fabs(projRetNaive - 1.0 / 3.0) <= 4.0 * projNaiveSd,
			WMsg("Negative control: naive own-grain projection retention must be 1/3 (4-sigma %.3f), got %.4f",
				4.0 * projNaiveSd, projRetNaive).c_str());

		const double rmsRetPass4 = std::sqrt(varOutH / varRecH);
		Assert::IsTrue(projRetPass4 >= 0.98,
			WMsg("Pass 4 must preserve the frame's own film grain >= 0.98 (own-grain projection retention), got %.4f", projRetPass4).c_str());
		Assert::IsTrue(rmsRetPass4 >= 0.98,
			WMsg("Pass 4 must not wipe fine-band RMS (no-wipe floor >= 0.98), got %.4f", rmsRetPass4).c_str());
	}

	// =========================================================================
	// 5. Per-Pixel 3x3 P7/P9 Camera Homography Warp on Camera Cells:
	//    1.5% Zoom + 1 deg Rotation Cuts Corner Error vs Flat Translation
	//    Negative Control, Preserves Object MV, and Fails Closed on Singular/NaN
	// =========================================================================
	TEST_METHOD(Pass4_CameraHomography3x3_ZoomAndRotation_CutsCornerErrorVsTranslation)
	{
		using namespace TdV2Pass4RedNs;
		constexpr int w = 96, h = 64, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		constexpr int objCx = 2, objCy = 1; // Foreground Object cell: x in [32, 48), y in [16, 32)

		// td-H (2026-11-29): one fixture builder, run per (homography, smooth-warp switch, object vector).
		// Reference peak = crisp canonical scene; current master = refScene warped by the exact homography on Camera cells
		// and by pure translation on the Object cell; the "flat" arm is the same input with hasCameraHomography = false,
		// i.e. per-cell vectors sampled from the homography at cell centres.
		struct HomogCase
		{
			TdV2Plane curMaster, curValley, outH, outFlat;
			double rmseH = 0.0, rmseFlat = 0.0;
			bool nanAllFinite = true;
			size_t nanCells = 0;
			bool nanClosureVisible = false;
		};
		auto runCase = [&](const double hMat[9], bool smoothWarp, double objVx, double objVy, bool withNanCheck) -> HomogCase
		{
			const Homography3x3 camH = Homography3x3::FromRowMajor9(hMat, true);
			const TdV2Plane refScene = SampleRichMasterGrid(w, h, 0.0, 0.0);
			HomogCase hc{ TdV2Plane(w, h, 0.0), TdV2Plane(w, h, 0.0), TdV2Plane(w, h, 0.0), TdV2Plane(w, h, 0.0) };
			CellMotionField mf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t ci = static_cast<size_t>(cy * cw + cx);
					if (cx == objCx && cy == objCy)
					{
						mf.cls[ci] = RegionMotionClass::Object;
						mf.vx[ci] = objVx;
						mf.vy[ci] = objVy;
					}
					else
					{
						const double ccx = (static_cast<double>(cx) + 0.5) * cellPx - 0.5;
						const double ccy = (static_cast<double>(cy) + 0.5) * cellPx - 0.5;
						double sx = ccx, sy = ccy;
						camH.Project(ccx, ccy, sx, sy);
						mf.vx[ci] = sx - ccx;
						mf.vy[ci] = sy - ccy;
						mf.camVx[ci] = mf.vx[ci];
						mf.camVy[ci] = mf.vy[ci];
					}
				}
			}
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					if (x / cellPx == objCx && y / cellPx == objCy)
					{
						hc.curMaster.at(x, y) = EvalRichMaster(static_cast<double>(x) + objVx, static_cast<double>(y) + objVy, w);
					}
					else
					{
						double sx = 0.0, sy = 0.0;
						camH.Project(static_cast<double>(x), static_cast<double>(y), sx, sy);
						hc.curMaster.at(x, y) = EvalRichMaster(sx, sy, w);
					}
				}
			}
			const TdV2Plane prevPeak = AddZeroMeanUniformNoise(refScene, 1.0, 8001u);
			const TdV2Plane nextPeak = AddZeroMeanUniformNoise(refScene, 1.0, 8002u);
			hc.curValley = AddZeroMeanUniformNoise(BoxBlur3x3(hc.curMaster, 1), 12.0, 8003u);

			Config cfg = MakePreset(Preset::Reference, Mode::On);
			cfg.pixelBoundKappa = 2.5;
			cfg.enableSmoothWarpVectors = smoothWarp;

			FrameProcessInput fHomog;
			fHomog.seq = 1u;
			fHomog.receivedY = hc.curValley;
			fHomog.hasCleanSplit = true;
			fHomog.cleanY = hc.curValley;
			fHomog.hasStepPrior = true;
			fHomog.estimatedStepDelta = 12.0;
			fHomog.prevPeak.cleanPlane = &prevPeak;
			fHomog.prevPeak.motion = &mf;
			fHomog.prevPeak.SetCameraHomography(hMat, true);
			fHomog.nextPeak.cleanPlane = &nextPeak;
			fHomog.nextPeak.motion = &mf;
			fHomog.nextPeak.SetCameraHomography(hMat, true);

			// Same-input negative control: per-cell translation only (hasCameraHomography = false).
			FrameProcessInput fFlatNegCtrl = fHomog;
			fFlatNegCtrl.prevPeak.cameraHomography.valid = false;
			fFlatNegCtrl.prevPeak.hasCameraHomography = false;
			fFlatNegCtrl.nextPeak.cameraHomography.valid = false;
			fFlatNegCtrl.nextPeak.hasCameraHomography = false;

			TdV2ReferenceEngine engH(cfg), engFlat(cfg);
			hc.outH = engH.ProcessFrame(fHomog).outputY;
			hc.outFlat = engFlat.ProcessFrame(fFlatNegCtrl).outputY;
			// Corner-cell (top-left + bottom-right interior) RMSE vs curMaster:
			auto cornerRmse = [&](const TdV2Plane& o)
			{
				return std::sqrt(0.5 * (PlaneMseRegion(hc.curMaster, o, 4, 4, 24, 20) +
				                        PlaneMseRegion(hc.curMaster, o, w - 24, h - 20, w - 4, h - 4)));
			};
			hc.rmseH = cornerRmse(hc.outH);
			hc.rmseFlat = cornerRmse(hc.outFlat);

			if (withNanCheck)
			{
				// Singular denominator (|w| <= 1e-6) & NaN homography (with hasCameraHomography = true!) must fail closed visibly:
				double nanH[9] = { std::numeric_limits<double>::quiet_NaN(), 0, 0, 0, 1, 0, 0, 0, 1 };
				FrameProcessInput fNanH = fHomog;
				fNanH.prevPeak.cameraHomography = Homography3x3::FromRowMajor9(nanH, true);
				fNanH.prevPeak.hasCameraHomography = true; // Explicit alias set alongside NaN matrix!
				StandInRegistry siNan;
				TdV2ReferenceEngine engNan(cfg);
				const FrameProcessResult resNan = engNan.ProcessFrame(fNanH, &siNan);
				for (double v : resNan.outputY.v)
					hc.nanAllFinite = hc.nanAllFinite && std::isfinite(v);
				hc.nanCells = resNan.nonFiniteCells;
				hc.nanClosureVisible = siNan.IsActive(StandInKind::NonFiniteClosure);
			}
			return hc;
		};

		// The fixture's foreground object vector (+2.0, -1.0): 2.24 px/f, above kFastObjectCutoffPx.
		const double objVx = 2.0, objVy = -1.0;
		const double objSpeed = std::sqrt(objVx * objVx + objVy * objVy);

		// (a) Original claim, isolated from the smooth-warp interpolation: with enableSmoothWarpVectors = false on BOTH arms,
		//     the exact 3x3 homography cuts corner RMSE versus piecewise-constant per-cell translation (1.5 % zoom + 1 deg).
		//     Bar: a regression guard that keeps at least half of the benefit measured on this deterministic fixture at
		//     6e4ad2c0a (ratio 3.6775 / 4.4985 = 0.8175, bar (1 + 0.8175) / 2).
		double hAffine[9] = {};
		BuildZoomRotateHomography(0.5 * w, 0.5 * h, 1.015, 1.0 * kPi / 180.0, hAffine);
		const HomogCase affineNearest = runCase(hAffine, false, objVx, objVy, true);
		constexpr double kMeasuredAffineNearestRatio = 0.8175;
		const double barAffineNearest = 0.5 * (1.0 + kMeasuredAffineNearestRatio);
		Assert::IsTrue(affineNearest.rmseH < barAffineNearest * affineNearest.rmseFlat,
			WMsg("(a) 3x3 Camera Homography must cut corner RMSE vs per-cell translation (smooth warp off): rmseHomog=%.3f rmseFlat=%.3f bar=%.4f",
				affineNearest.rmseH, affineNearest.rmseFlat, barAffineNearest).c_str());

		// (b) Shipping point: the default configuration interpolates cell vectors bilinearly (enableSmoothWarpVectors ON),
		//     which reproduces an AFFINE field exactly away from the border, so the claim that matters there is projective:
		//     H = K R K^-1 for a camera yaw of 2 deg and pitch of 1 deg about the optical centre, focal length f = w / 2.
		//     Bar: half of the benefit measured at 6e4ad2c0a (ratio 4.2483 / 4.4574 = 0.9531, bar (1 + 0.9531) / 2).
		Assert::IsTrue(MakePreset(Preset::Reference, Mode::On).enableSmoothWarpVectors,
			L"(b) runs at the default configuration: smooth warp vectors ON");
		double hProj[9] = {};
		{
			const double f = 0.5 * w, cx0 = 0.5 * w, cy0 = 0.5 * h;
			const double yaw = 2.0 * kPi / 180.0, pitch = 1.0 * kPi / 180.0;
			const double cyw = std::cos(yaw), syw = std::sin(yaw), cpt = std::cos(pitch), spt = std::sin(pitch);
			const double R[9] = { cyw, syw * spt, syw * cpt, 0.0, cpt, -spt, -syw, cyw * spt, cyw * cpt };
			const double K[9] = { f, 0.0, cx0, 0.0, f, cy0, 0.0, 0.0, 1.0 };
			const double Ki[9] = { 1.0 / f, 0.0, -cx0 / f, 0.0, 1.0 / f, -cy0 / f, 0.0, 0.0, 1.0 };
			double T[9] = {};
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j)
					for (int k = 0; k < 3; ++k)
						T[i * 3 + j] += R[i * 3 + k] * Ki[k * 3 + j];
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j)
					for (int k = 0; k < 3; ++k)
						hProj[i * 3 + j] += K[i * 3 + k] * T[k * 3 + j];
			const double n8 = hProj[8];
			for (double& v : hProj)
				v /= n8;
		}
		Assert::IsTrue(std::fabs(hProj[6]) > 0.0 && std::fabs(hProj[7]) > 0.0, L"(b) homography must be projective (h6, h7 != 0)");
		const HomogCase projectiveDefault = runCase(hProj, true, objVx, objVy, false);
		constexpr double kMeasuredProjectiveDefaultRatio = 0.9531;
		const double barProjectiveDefault = 0.5 * (1.0 + kMeasuredProjectiveDefaultRatio);
		Assert::IsTrue(projectiveDefault.rmseH < barProjectiveDefault * projectiveDefault.rmseFlat,
			WMsg("(b) Projective homography at the default configuration must beat interpolated cell vectors at the corners: rmseHomog=%.3f rmseFlat=%.3f bar=%.4f",
				projectiveDefault.rmseH, projectiveDefault.rmseFlat, barProjectiveDefault).c_str());

		// Object cell: the fixture object moves 2.24 px/f > kFastObjectCutoffPx, so the continuum motion gate's designed
		// hard zero applies and the Object cell stays bit-exact (the homography does not override it either).
		Assert::IsTrue(objSpeed > kFastObjectCutoffPx, L"Fixture object must move faster than kFastObjectCutoffPx");
		for (const HomogCase* hc : { &affineNearest, &projectiveDefault })
		{
			double maxObjDelta = 0.0;
			for (int y = objCy * cellPx; y < (objCy + 1) * cellPx; ++y)
				for (int x = objCx * cellPx; x < (objCx + 1) * cellPx; ++x)
					maxObjDelta = (std::max)(maxObjDelta, std::fabs(hc->outH.at(x, y) - hc->curValley.at(x, y)));
			Assert::AreEqual(0.0, maxObjDelta, 0.0, L"Fast Object cell (> kFastObjectCutoffPx) must keep the designed hard-zero weight");
		}
		// A slow object (speed kStillObjectSpeedPx along the same direction, where the motion gate is 1 by construction)
		// must recover with its own object MV next to Camera cells warped by the homography.
		const double slowScale = kStillObjectSpeedPx / objSpeed;
		const HomogCase slowObject = runCase(hAffine, true, objVx * slowScale, objVy * slowScale, false);
		const double objMseHomog = PlaneMseRegion(slowObject.curMaster, slowObject.outH, 34, 18, 46, 30);
		const double objMseRec = PlaneMseRegion(slowObject.curMaster, slowObject.curValley, 34, 18, 46, 30);
		Assert::IsTrue(objMseHomog < objMseRec,
			WMsg("Slow foreground Object cell must still recover using its own object MV: mseOut=%.3f mseRec=%.3f", objMseHomog, objMseRec).c_str());
		// The homography applies to Camera cells only: in the Object cell both arms use the object's own MV, so the homography
		// arm must not be worse there than the per-cell-translation arm (overriding the Object cell with the camera
		// homography would warp it with the wrong motion).
		const double objMseFlat = PlaneMseRegion(slowObject.curMaster, slowObject.outFlat, 34, 18, 46, 30);
		Assert::IsTrue(objMseHomog <= objMseFlat,
			WMsg("Camera homography must not override the Object cell: mseHomogArm=%.3f mseFlatArm=%.3f", objMseHomog, objMseFlat).c_str());

		Assert::IsTrue(affineNearest.nanAllFinite, L"NaN cameraHomography leaked non-finite output pixel!");
		Assert::IsTrue(affineNearest.nanCells > 0u && affineNearest.nanClosureVisible,
			L"NaN cameraHomography with hasCameraHomography=true must visibly increment nonFiniteCells and engage NonFiniteClosure!");
	}

	// =========================================================================
	// 6. realTimeLmOnly = true: Leaves Fine Band H Bit-Exact Untouched and
	//    Skips Layer-4 Guard on Luma & Chroma While Repairing L+M Compression
	// =========================================================================
	TEST_METHOD(Pass4_RealTimeLmOnly_LeavesFineBandBitExactAndSkipsLayer4)
	{
		using namespace TdV2Pass4RedNs;
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const size_t nCells = static_cast<size_t>(cw * ch);

		const TdV2Plane master = SampleRichMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane prevPeak = AddZeroMeanUniformNoise(master, 1.5, 9001u);
		const TdV2Plane nextPeak = AddZeroMeanUniformNoise(master, 1.5, 9002u);
		const TdV2Plane cleanVal = AddZeroMeanUniformNoise(BoxBlur3x3(master, 2), 14.0, 9003u);

		// Add film grain so receivedY = cleanVal + ownGrain:
		std::mt19937 rng(9004u);
		std::normal_distribution<double> gDist(0.0, 2.5);
		TdV2Plane recVal = cleanVal;
		for (double& v : recVal.v)
			v += gDist(rng);

		const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		Config cfgLm = MakePreset(Preset::Reference, Mode::On);
		cfgLm.realTimeLmOnly = true;
		cfgLm.pixelBoundKappa = 2.0;

		FrameProcessInput fIn;
		fIn.seq = 1u;
		fIn.receivedY = recVal;
		fIn.hasCleanSplit = true;
		fIn.cleanY = cleanVal;
		fIn.retainedGrainVar.assign(nCells, 0.5);
		fIn.hasStepPrior = true;
		fIn.estimatedStepDelta = 14.0;
		fIn.prevPeak.cleanPlane = &prevPeak;
		fIn.prevPeak.motion = &stillMv;
		fIn.nextPeak.cleanPlane = &nextPeak;
		fIn.nextPeak.motion = &stillMv;

		StandInRegistry si;
		TdV2ReferenceEngine eng(cfgLm);
		const FrameProcessResult res = eng.ProcessFrame(fIn, &si);

		Assert::IsTrue(res.realTimeLmOnlyActive, L"realTimeLmOnlyActive telemetry flag must be true");
		Assert::IsTrue(si.IsActive(StandInKind::RealTimeLmOnlyActive), L"RealTimeLmOnlyActive stand-in must engage");
		Assert::AreEqual(static_cast<size_t>(0), res.guardViolationCells, L"Layer-4 guard must be completely bypassed");

		// Every cell H-band weight must be bit-exact 0.0:
		for (size_t c = 0; c < nCells; ++c)
		{
			for (int k = 0; k < kMaxBlendRefs; ++k)
				Assert::AreEqual(0.0, res.lumaCellWeights[2][k][c], 0.0, L"W_H must be bit-exact 0.0 in realTimeLmOnly");
		}
		// Algebraic own-grain identity: outputY - receivedY == outputClean - cleanY (zero Layer-4 perturbation!):
		for (size_t i = 0; i < recVal.v.size(); ++i)
		{
			const double dRec = res.outputY.v[i] - recVal.v[i];
			const double dClean = res.outputClean.v[i] - cleanVal.v[i];
			Assert::AreEqual(dClean, dRec, 1e-11, L"realTimeLmOnly must preserve ownGrain = receivedY - cleanY algebraically");
		}

		// L+M bands must still actively repair clean compression loss vs Mode::Off negative control (0.0 dB):
		const double cleanGainDb = PlanePsnrDeltaDb(master, cleanVal, res.outputClean, 4, 4, w - 4, h - 4);
		Assert::IsTrue(cleanGainDb >= 1.2,
			WMsg("realTimeLmOnly must still recover >= +1.2 dB on L+M bands vs 0.0 dB Off control, got %+.3f dB", cleanGainDb).c_str());
	}

	// =========================================================================
	// 7. Forensic Peak v2: Locks Period P=5 and Asymmetric 3+5 (P=8, Secondary
	//    Phase 3) Mini-GOPs + Sliding-Window Median Innovation + Aligned Gate
	// =========================================================================
	TEST_METHOD(Pass4_ForensicPeakV2_LocksPeriod5_And3Plus5_WithMedianInnovationAndAlignedGate)
	{
		using namespace TdV2Pass4RedNs;

		ForensicPeakV2Config fCfg;
		fCfg.enableForensicGopPeakV2 = true;
		fCfg.enableCadenceLock = true;

		// (A) Period-5 Mini-GOP cadence (noct120-style P = 5, peak at phase 2):
		TdV2FrameRoleDetector detP5(2, fCfg);
		for (uint64_t t = 0; t < 20u; ++t)
		{
			const bool isP5Peak = ((t % 5u) == 2u);
			FrameRoleEvidence ev;
			ev.seq = t;
			ev.sourceBits = 10;
			ev.qualityScore = isP5Peak ? 0.86 : 0.34;
			ev.forensicPeakScore = ev.qualityScore;
			ev.hasForensicScore = true;
			ev.alignedSharpnessScore = isP5Peak ? 0.80 : 0.42;
			ev.hasAlignedSharpness = true;
			detP5.PushAndClassify(ev);
		}
		Assert::IsTrue(detP5.CadenceLock().IsLocked(), L"ForensicGopCadenceLock must lock onto period P = 5");
		Assert::AreEqual(5, detP5.CadenceLock().LockedPeriod(), L"Expected locked period 5");
		Assert::AreEqual(2, detP5.CadenceLock().LockedPhase(), L"Expected locked primary phase 2");
		Assert::AreEqual(-1, detP5.CadenceLock().SecondaryPhase(), L"Single-peak P=5 must have SecondaryPhase == -1");

		// (B) Asymmetric 3 + 5 Mini-GOP (P = 8, primary I/P at phase 0, secondary anchor B at phase 3, mer_dark-style):
		TdV2FrameRoleDetector det35(2, fCfg);
		std::vector<QualityPattern::FrameRole> roles35(32, QualityPattern::FrameRole::Unknown);
		auto recordDec = [&](const FrameRoleDecision& d)
		{
			for (const auto& fl : d.flushedBeforeCut)
				if (fl.produced && fl.record.seq < roles35.size())
					roles35[static_cast<size_t>(fl.record.seq)] = static_cast<QualityPattern::FrameRole>(fl.record.role);
			if (d.produced && d.record.seq < roles35.size())
				roles35[static_cast<size_t>(d.record.seq)] = static_cast<QualityPattern::FrameRole>(d.record.role);
		};
		for (uint64_t t = 0; t < 32u; ++t)
		{
			const uint64_t ph = t % 8u;
			const bool isPri = (ph == 0u);
			const bool isSec = (ph == 3u);
			FrameRoleEvidence ev;
			ev.seq = t;
			ev.sourceBits = 10;
			ev.qualityScore = isPri ? 0.90 : (isSec ? 0.72 : 0.28);
			ev.forensicPeakScore = ev.qualityScore;
			ev.hasForensicScore = true;
			ev.alignedSharpnessScore = isPri ? 0.85 : (isSec ? 0.68 : 0.35);
			ev.hasAlignedSharpness = true;
			recordDec(det35.PushAndClassify(ev));
		}
		for (const auto& fl : det35.FlushEndOfStream())
			recordDec(fl);

		Assert::IsTrue(det35.CadenceLock().IsLocked(), L"ForensicGopCadenceLock must lock onto 3+5 period-8 GOP");
		Assert::AreEqual(8, det35.CadenceLock().LockedPeriod(), L"Expected locked period 8 for 3+5 GOP");
		Assert::AreEqual(0, det35.CadenceLock().LockedPhase(), L"Expected primary phase 0");
		Assert::AreEqual(3, det35.CadenceLock().SecondaryPhase(), L"Expected secondary peak phase 3 for 3+5 GOP");
		Assert::IsTrue(det35.CadenceLock().IsPeakPhase(16u) && det35.CadenceLock().IsPeakPhase(19u),
			L"Both phase 0 and secondary phase 3 must be recognized as peak phases");
		Assert::IsFalse(det35.CadenceLock().IsPeakPhase(17u), L"Valley phase 1 must NOT be promoted to Peak");
		Assert::IsTrue(roles35[19] == QualityPattern::FrameRole::Peak, L"Frame 19 (phase 3) must be classified as Peak");

		// (C) Sliding-window median NormalizeInnovationCue vs saturated windowMedian=0 negative control:
		const double valleyInnov = 6.2;
		const double peakInnov = 12.8;
		const double winMed = 6.2;
		const double satContrastNegCtrl = NormalizeInnovationCue(peakInnov, 0.0) - NormalizeInnovationCue(valleyInnov, 0.0);
		const double medContrastPass4 = NormalizeInnovationCue(peakInnov, winMed) - NormalizeInnovationCue(valleyInnov, winMed);
		Assert::IsTrue(satContrastNegCtrl < 0.04, L"Pre-Pass-4 unnormalized tanh saturates on high-motion ratios (<0.04 contrast)");
		Assert::IsTrue(medContrastPass4 > 0.35,
			WMsg("Pass 4 median-normalized innovation cue must restore >0.35 peak-valley contrast, got %.4f", medContrastPass4).c_str());

		// (D) AlignedSharpness Precision Gate: reject spurious motion-only periodic spikes when alignedSharpness disagrees!
		TdV2FrameRoleDetector detSpurious(2, fCfg);
		for (uint64_t t = 0; t < 24u; ++t)
		{
			const bool fakeSpike = ((t % 4u) == 0u);
			FrameRoleEvidence ev;
			ev.seq = t;
			ev.sourceBits = 10;
			ev.qualityScore = fakeSpike ? 0.85 : 0.35;
			ev.forensicPeakScore = ev.qualityScore;
			ev.hasForensicScore = true;
			// Motion-induced forensic spike is actually BLURRIER than surrounding frames!
			ev.alignedSharpnessScore = fakeSpike ? 0.40 : 0.58;
			ev.hasAlignedSharpness = true;
			detSpurious.PushAndClassify(ev);
		}
		Assert::IsFalse(detSpurious.CadenceLock().IsLocked(),
			L"AlignedSharpness precision gate must block false cadence lock when candidate peak phase is not sharper!");
	}

	// =========================================================================
	// 8A. CPU vs GPU (WARP) 1:1 Parity + Exact VRAM Accounting + Band-Ring NaN
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass4_CpuVsGpuWarp_Parity_VramAccounting_AndBandRingNanSafety)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass4_CpuVsGpuWarp_Parity_VramAccounting_AndBandRingNanSafety)
	{
		using namespace TdV2Pass4RedNs;
		WarpContext ctx;
		RunPass4GpuParityAndSafetySuite(ctx.gpu, ctx.dispatch);
	}

	// =========================================================================
	// 8B. CPU vs Physical NVIDIA Hardware GPU (RTX 3050 Ti) 1:1 Parity & Safety
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass4_CpuVsGpuHardware3050Ti_ParityAndVram)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass4_CpuVsGpuHardware3050Ti_ParityAndVram)
	{
		using namespace TdV2Pass4RedNs;
		HardwareNvidiaContext hw;
		std::string reason;
		const bool ok = hw.TryInitHardwareNvidia(reason);
		if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"TdV2Pass4RedTeamTests::Pass4_CpuVsGpuHardware3050Ti_ParityAndVram",
				ok,
				reason))
		{
			return;
		}
		const std::string banner = "[Pass4-HW-GPU] Running 1:1 CPU vs GPU parity on hardware adapter: " + hw.adapterDescription + "\n";
		Logger::WriteMessage(banner.c_str());
		RunPass4GpuParityAndSafetySuite(hw.gpu, hw.dispatch);
	}
};

} // namespace Tests
