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
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Metrics.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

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

	template<typename... Args>
	static std::wstring WMsg(const char* fmt, Args... args)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, args...);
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

	static void AssertCleanCapturedLog(const std::string& capturedLog, const char* context)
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
			if (log == nullptr) return;

			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			if (d3d11 == nullptr) return;
			gpu = d3d11->gpu;
			if (gpu == nullptr) return;

			dispatch = pl_dispatch_create(log, gpu);
		}

		~WarpContext()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (log) pl_log_destroy(&log);
		}

		void AssertReady() const
		{
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
		}

		void AssertCleanLog(const char* context = nullptr) const
		{
			AssertCleanCapturedLog(capturedLog, context);
		}

		WarpContext(const WarpContext&) = delete;
		WarpContext& operator=(const WarpContext&) = delete;
	};

	struct HardwareNvidiaContext
	{
		std::string capturedLog;
		pl_log log = nullptr;
		IDXGIAdapter1* boundAdapter = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		std::string adapterDescription;
		uint32_t vendorId = 0;

		static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
		{
			if (priv != nullptr && msg != nullptr && level <= PL_LOG_WARN)
			{
				auto* self = static_cast<HardwareNvidiaContext*>(priv);
				if (self->capturedLog.size() < 65536u)
				{
					self->capturedLog += msg;
					self->capturedLog += "\n";
				}
			}
		}

		bool TryInitHardwareNvidia(std::string& outReason)
		{
			struct ComFactoryGuard { IDXGIFactory1* p = nullptr; ~ComFactoryGuard() { if (p) p->Release(); } } facGuard;
			const HRESULT hrFac = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&facGuard.p));
			if (FAILED(hrFac) || facGuard.p == nullptr)
			{
				outReason = "CreateDXGIFactory1 failed";
				return false;
			}

			IDXGIAdapter1* chosen = nullptr;
			for (UINT idx = 0;; ++idx)
			{
				struct ComAdapterGuard { IDXGIAdapter1* p = nullptr; ~ComAdapterGuard() { if (p) p->Release(); } } candGuard;
				if (facGuard.p->EnumAdapters1(idx, &candGuard.p) == DXGI_ERROR_NOT_FOUND)
					break;
				DXGI_ADAPTER_DESC1 desc{};
				if (SUCCEEDED(candGuard.p->GetDesc1(&desc)))
				{
					char utf8Name[256] = {};
					WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8Name, sizeof(utf8Name) - 1, nullptr, nullptr);
					const bool isSw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
					                  (desc.VendorId == 0x1414 && desc.DeviceId == 0x8C);
					if (!isSw && desc.VendorId == 0x10DE)
					{
						chosen = candGuard.p;
						candGuard.p = nullptr;
						adapterDescription = utf8Name;
						vendorId = desc.VendorId;
						break;
					}
				}
			}
			if (chosen == nullptr)
			{
				outReason = "no non-software NVIDIA DXGI adapter (VendorId 0x10DE) found";
				return false;
			}
			boundAdapter = chosen;

			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &HardwareNvidiaContext::OnPlLog;
			lp.log_priv = this;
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
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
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
			if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (boundAdapter) boundAdapter->Release();
			if (log) pl_log_destroy(&log);
		}

		void AssertCleanLog(const char* context = nullptr) const
		{
			AssertCleanCapturedLog(capturedLog, context);
		}

		HardwareNvidiaContext() = default;
		HardwareNvidiaContext(const HardwareNvidiaContext&) = delete;
		HardwareNvidiaContext& operator=(const HardwareNvidiaContext&) = delete;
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
		TexGuard guard(gpu, pl_tex_create(gpu, &tp));
		Assert::IsNotNull(guard.tex, L"UploadR32Tex create failed");
		std::vector<float> buf(p.v.size());
		for (size_t i = 0; i < p.v.size(); ++i)
			buf[i] = static_cast<float>(p.v[i]);
		pl_tex_transfer_params x{};
		x.tex = guard.tex;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"UploadR32Tex upload failed");
		return guard;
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
		TexGuard guard(gpu, pl_tex_create(gpu, &tp));
		Assert::IsNotNull(guard.tex, L"UploadUvPairTex create failed");
		std::vector<float> buf(cb.v.size() * 2u);
		for (size_t i = 0; i < cb.v.size(); ++i)
		{
			buf[i * 2u + 0u] = static_cast<float>(cb.v[i]);
			buf[i * 2u + 1u] = static_cast<float>(cr.v[i]);
		}
		pl_tex_transfer_params x{};
		x.tex = guard.tex;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"UploadUvPairTex upload failed");
		return guard;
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
		double maxDiffPar = 0.0;
		int maxDiffX = -1, maxDiffY = -1;
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double d = std::fabs(cpuRes.outputY.at(x, y) - gpuOutY.at(x, y));
				if (d > maxDiffPar) { maxDiffPar = d; maxDiffX = x; maxDiffY = y; }
			}
		}
		const size_t mdCell = (maxDiffX >= 0 && maxDiffY >= 0)
			? (static_cast<size_t>(maxDiffY / cellPx) * static_cast<size_t>(cw) + static_cast<size_t>(maxDiffX / cellPx))
			: 0u;
		Assert::IsTrue(maxDiffPar <= 1e-3,
			WMsg("Pass 4 CPU vs GPU Luma parity maxAbsDiff=%.6f codes exceeded 1e-3 at (%d,%d) cell=%zu cpu=%.6f gpu=%.6f cpuW=%.4f gpuW=%.4f",
				maxDiffPar, maxDiffX, maxDiffY, mdCell,
				(maxDiffX >= 0) ? cpuRes.outputY.at(maxDiffX, maxDiffY) : 0.0,
				(maxDiffX >= 0) ? gpuOutY.at(maxDiffX, maxDiffY) : 0.0,
				(mdCell < cpuRes.tdMaps.size()) ? static_cast<double>(cpuRes.tdMaps[mdCell].f[TdMapsView::kTrailConfidence0]) : -1.0,
				(mdCell < go.tdMaps.size()) ? static_cast<double>(go.tdMaps[mdCell].f[TdMapsView::kTrailConfidence0]) : -1.0).c_str());
		Assert::AreEqual(cpuRes.fastObjectMaskedCells, go.fastObjectMaskedCells, L"fastObjectMaskedCells CPU vs GPU mismatch");
		Assert::AreEqual(static_cast<size_t>(1), go.fastObjectMaskedCells, L"Expected 1 fastObjectMasked cell");
		Assert::IsTrue(gpuSi.IsActive(StandInKind::FastObjectMaskActive), L"GPU must engage FastObjectMaskActive");

		// Verify sharp row 2 (y in [32, 48)) was NOT smudged by blurrier refs on GPU either!
		const double mseSharpCur = PlaneMseRegion(master, curMixed, 0, 32, w, h);
		const double mseSharpGpu = PlaneMseRegion(master, gpuOutY, 0, 32, w, h);
		Assert::IsTrue(mseSharpGpu <= mseSharpCur + 1e-4,
			WMsg("GPU smudged sharp current frame using blurrier refs: mseCur=%.6f mseGpu=%.6f", mseSharpCur, mseSharpGpu).c_str());

		// -----------------------------------------------------------------
		// (2) RealTime & Reference L+M-only CPU vs GPU Parity (H untouched, Layer-4 skipped):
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
		// #12 + PROD-9.3: RealTime CPU HalfResLowBandSplit matches GPU RealTime within <= 1e-3 AND actively repairs L+M!
		const double maxDiffLmRt = MaxAbsPlaneDiff(cpuLmRes.outputY, gpuLmOut);
		Assert::IsTrue(maxDiffLmRt <= 1e-3,
			WMsg("RealTime realTimeLmOnly CPU vs GPU maxAbsDiff=%.6f exceeded 1e-3", maxDiffLmRt).c_str());
		Assert::IsTrue(MaxAbsPlaneDiff(curMixed, gpuLmOut) > 0.5,
			L"RealTime realTimeLmOnly GPU output must perform non-trivial L+M repair");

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
		Assert::IsTrue(maxDiffLmRef <= 1e-3,
			WMsg("Reference realTimeLmOnly CPU vs GPU maxAbsDiff=%.6f exceeded 1e-3", maxDiffLmRef).c_str());

		// -----------------------------------------------------------------
		// (3) 3x3 Camera Homography Warp CPU vs GPU Parity (Luma + 4:2:0 Chroma, distinct prev/next H):
		// -----------------------------------------------------------------
		double hPrev9[9] = {}, hNext9[9] = {};
		BuildZoomRotateHomography(0.5 * w, 0.5 * h, 1.015, 1.0 * kPi / 180.0, hPrev9);
		BuildZoomRotateHomography(0.5 * w, 0.5 * h, 1.0 / 1.015, -1.0 * kPi / 180.0, hNext9);
		const Homography3x3 hPrevObj = Homography3x3::FromRowMajor9(hPrev9, true);
		const Homography3x3 hNextObj = Homography3x3::FromRowMajor9(hNext9, true);
		std::array<double, 9> hPrevArr{}, hNextArr{};
		for (int i = 0; i < 9; ++i)
		{
			hPrevArr[static_cast<size_t>(i)] = hPrev9[i];
			hNextArr[static_cast<size_t>(i)] = hNext9[i];
		}

		// Invert hPrev / hNext onto reference grids so warping prevCb with hPrev and nextCb with hNext both align to curCb!
		double hPrevInv9[9] = {}, hNextInv9[9] = {};
		BuildZoomRotateHomography(0.5 * w, 0.5 * h, 1.0 / 1.015, -1.0 * kPi / 180.0, hPrevInv9);
		BuildZoomRotateHomography(0.5 * w, 0.5 * h, 1.015, 1.0 * kPi / 180.0, hNextInv9);
		const Homography3x3 hPrevInv = Homography3x3::FromRowMajor9(hPrevInv9, true);
		const Homography3x3 hNextInv = Homography3x3::FromRowMajor9(hNextInv9, true);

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
				double plx = lx, ply = ly, nlx = lx, nly = ly;
				hPrevInv.Project(lx, ly, plx, ply);
				hNextInv.Project(lx, ly, nlx, nly);
				prevCb.at(ux, uy) = EvalChromaMasterCb(plx * 0.5, ply * 0.5, cW);
				prevCr.at(ux, uy) = EvalChromaMasterCr(plx * 0.5, ply * 0.5, cH);
				nextCb.at(ux, uy) = EvalChromaMasterCb(nlx * 0.5, nly * 0.5, cW);
				nextCr.at(ux, uy) = EvalChromaMasterCr(nlx * 0.5, nly * 0.5, cH);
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
		cIn.prevPeak.SetCameraHomography(hPrevArr, true);
		cIn.nextPeak.cleanCb = &nextCb;
		cIn.nextPeak.cleanCr = &nextCr;
		cIn.nextPeak.lumaMotion = &camMv;
		cIn.nextPeak.SetCameraHomography(hNextArr, true);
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
		cgi.prevPeak.cameraHomography = hPrevObj;
		cgi.prevPeak.hasCameraHomography = true;
		cgi.nextPeak.cleanUvTex = tNextUv.tex;
		cgi.nextPeak.lumaMotion = &camMv;
		cgi.nextPeak.cameraHomography = hNextObj;
		cgi.nextPeak.hasCameraHomography = true;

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
		Assert::IsTrue(maxCbDiff <= 1e-3 && maxCrDiff <= 1e-3,
			WMsg("Pass 4 Chroma 3x3 Homography CPU vs GPU maxDiff Cb=%.6f Cr=%.6f exceeded 1e-3", maxCbDiff, maxCrDiff).c_str());

		// -----------------------------------------------------------------
		// (4) Exact Persistent VRAM Accounting + Chroma Budget Negative Control:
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
		const uint64_t estLumaPlusChroma = vUser.levels[0];
		const uint64_t estLumaOnly = vUser.levels[1];
		const uint64_t allocLuma = gVram.eng.AllocatedPersistentLumaVramBytes();
		Assert::IsTrue(allocLuma <= estLumaOnly && (estLumaOnly - allocLuma) <= 128u,
			WMsg("Pass 4 Luma persistent VRAM drift: alloc=%.0f est=%.0f",
				static_cast<double>(allocLuma), static_cast<double>(estLumaOnly)).c_str());
		// #17b Negative control: adding active chroma must strictly exceed luma-only budget and fit luma+chroma budget.
		const uint64_t chromaEstBytes = TdV2GpuEngine::EstimatedChromaVramBytesFor(
			w, h, DeliveredChromaFormat::Yuv420, ChromaSubsampling::Yuv420);
		Assert::IsTrue(chromaEstBytes > 0u && estLumaPlusChroma == estLumaOnly + chromaEstBytes,
			L"VramUser level[0] must strictly budget luma + active chroma above level[1]");
		Assert::IsTrue(estLumaOnly < allocLuma + chromaEstBytes,
			L"Negative control: luma-only budget must be strictly insufficient once chroma is active");

		// -----------------------------------------------------------------
		// (5) Band-Ring hasNonFinite Fast-Flag NaN Injection + Paired Blast-Radius Isolation (#8):
		// -----------------------------------------------------------------
		// Frame 2 with clean cached refs -> verify bandRingHits >= 2.
		giVram.seq = 2u;
		giVram.faceMask = nullptr;
		agVram.arena.BeginFrame();
		Assert::IsTrue(gVram.eng.ProcessFrameGpu(gpu, dispatch, giVram, goVram, &agVram.arena));
		Assert::IsTrue(goVram.bandRingHits >= 2u, L"Expected >= 2 bandRing hits on clean frame 2");
		Assert::AreEqual(static_cast<size_t>(0), goVram.nonFiniteCells, L"Clean frame must have 0 nonFiniteCells");

		// Paired finite-baseline vs single-NaN band-ring blast-radius isolation on a 352x352 (22x22 cell)
		// periodic 16x16-tiled scene with even-symmetric orthogonal L+M+H errors (period-8 M-band peak)
		// and A2e/EB active (hasStepPrior = false): (22-6)^2 = 256 > 484/2 strict interior cells guarantee
		// an exact bit-identical median A2e prior under norm16 + half-res L across miss (seq 3) and ring hit (seq 4)!
		{
			constexpr int isoW = 352, isoH = 352;
			constexpr int isoCw = isoW / cellPx, isoCh = isoH / cellPx;
			const CellMotionField isoStillMv = CellMotionField::Uniform(isoCw, isoCh, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

			TdV2Plane curIso(isoW, isoH, 0.0), refAIso(isoW, isoH, 0.0), refBIso(isoW, isoH, 0.0);
			for (int y = 0; y < isoH; ++y)
			{
				const int ty = y & 15;
				for (int x = 0; x < isoW; ++x)
				{
					const int tx = x & 15;
					const double masterV = 500.0 + 40.0 * std::cos(2.0 * kPi * (tx + 0.5) / 16.0) * std::cos(2.0 * kPi * (ty + 0.5) / 16.0);
					const double lA = 4.0 * std::cos(2.0 * kPi * (tx + 0.5) / 16.0);
					const double lB = 4.0 * std::cos(2.0 * kPi * (ty + 0.5) / 16.0);
					const double mCur = 12.0 * std::cos(2.0 * kPi * (tx + 0.5) / 8.0) * std::cos(2.0 * kPi * (ty + 0.5) / 8.0);
					const double mA = 3.0 * std::cos(2.0 * kPi * (tx + 0.5) / 8.0);
					const double mB = 3.0 * std::cos(2.0 * kPi * (ty + 0.5) / 8.0);
					const double hCur = 8.0 * static_cast<double>((((tx + ty) & 1) * 2) - 1);
					const double hA = 3.0 * static_cast<double>(((tx & 1) * 2) - 1);
					const double hB = 3.0 * static_cast<double>(((ty & 1) * 2) - 1);
					curIso.at(x, y) = static_cast<double>(static_cast<float>(masterV + 9.0 + mCur + hCur));
					refAIso.at(x, y) = static_cast<double>(static_cast<float>(masterV + lA + mA + hA));
					refBIso.at(x, y) = static_cast<double>(static_cast<float>(masterV + lB + mB + hB));
				}
			}
			TdV2Plane nanRef = refAIso;
			nanRef.at(4, 4) = std::numeric_limits<double>::quiet_NaN(); // Poison cell (0, 0) only (4 + rBase=8 < 16)!

			Config cfgIso = cfgVram;
			cfgIso.enableA2eEmpiricalPrior = true;
			cfgIso.enableEmpiricalBayesShrinkage = true;

			ArenaGuard agIso(gpu);
			Assert::IsTrue(agIso.arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(gpu, isoW, isoH, cfgIso), VpSkeleton::Tier::T2)));
			LumaGpuGuard gIsoBase(gpu, cfgIso);
			LumaGpuGuard gIsoNan(gpu, cfgIso);

			TexGuard tIsoCur = UploadR32Tex(gpu, curIso);
			TexGuard tIsoRefA = UploadR32Tex(gpu, refAIso);
			TexGuard tIsoRefB = UploadR32Tex(gpu, refBIso);
			TexGuard tIsoNanRef = UploadR32Tex(gpu, nanRef);
			TexGuard tIsoOutY = CreateStorableTex(gpu, isoW, isoH, VpSkeleton::TexFormat::R32F);
			TexGuard tIsoOutCl = CreateStorableTex(gpu, isoW, isoH, VpSkeleton::TexFormat::R32F);

			auto makeIsoIn = [&](uint64_t seq, pl_tex prevTex, uint64_t prevSeq) -> GpuFrameInput
			{
				GpuFrameInput gi{};
				gi.seq = seq;
				gi.w = isoW;
				gi.h = isoH;
				gi.receivedYTex = tIsoCur.tex;
				gi.cleanYTex = tIsoCur.tex;
				gi.hasCleanSplit = true;
				gi.hasStepPrior = false; // Force A2e empirical prior + EB shrinkage active!
				gi.prevPeak.cleanTex = prevTex;
				gi.prevPeak.cleanSeq = prevSeq;
				gi.prevPeak.motion = &isoStillMv;
				gi.nextPeak.cleanTex = tIsoRefB.tex;
				gi.nextPeak.cleanSeq = 11u;
				gi.nextPeak.motion = &isoStillMv;
				return gi;
			};

			// Warm up frames 1..2 identically on both engines so carry + ring state match before seq 12.
			for (uint64_t warmSeq = 1u; warmSeq <= 2u; ++warmSeq)
			{
				GpuFrameOutput goWarm{};
				goWarm.outputYTex = tIsoOutY.tex;
				goWarm.outputCleanTex = tIsoOutCl.tex;
				agIso.arena.BeginFrame();
				Assert::IsTrue(gIsoBase.eng.ProcessFrameGpu(gpu, dispatch, makeIsoIn(warmSeq, tIsoRefA.tex, 10u), goWarm, &agIso.arena));
				agIso.arena.BeginFrame();
				Assert::IsTrue(gIsoNan.eng.ProcessFrameGpu(gpu, dispatch, makeIsoIn(warmSeq, tIsoRefA.tex, 10u), goWarm, &agIso.arena));
			}

			for (uint64_t stepSeq = 3u; stepSeq <= 4u; ++stepSeq)
			{
				GpuFrameOutput goBase{};
				goBase.outputYTex = tIsoOutY.tex;
				goBase.outputCleanTex = tIsoOutCl.tex;
				goBase.readbackCellDiagnostics = true;
				agIso.arena.BeginFrame();
				Assert::IsTrue(gIsoBase.eng.ProcessFrameGpu(gpu, dispatch, makeIsoIn(stepSeq, tIsoRefA.tex, 12u), goBase, &agIso.arena));
				const TdV2Plane baseOut = DownloadR32Tex(gpu, tIsoOutY.tex);

				StandInRegistry nanSi;
				GpuFrameOutput goNan{};
				goNan.outputYTex = tIsoOutY.tex;
				goNan.outputCleanTex = tIsoOutCl.tex;
				goNan.readbackCellDiagnostics = true;
				agIso.arena.BeginFrame();
				Assert::IsTrue(gIsoNan.eng.ProcessFrameGpu(gpu, dispatch, makeIsoIn(stepSeq, tIsoNanRef.tex, 12u), goNan, &agIso.arena, &nanSi));
				const TdV2Plane nanOut = DownloadR32Tex(gpu, tIsoOutY.tex);

				for (double v : nanOut.v)
					Assert::IsTrue(std::isfinite(v), L"NaN leaked into GPU outputYTex!");
				Assert::IsTrue(goNan.nonFiniteCells > 0u,
					L"bandRing_ hasNonFinite flag must propagate nonFiniteCells > 0 on both miss and ring hit!");
				Assert::IsTrue(nanSi.IsActive(StandInKind::NonFiniteClosure),
					L"NonFiniteClosure stand-in must engage visibly on cached NaN reference!");
				if (stepSeq == 4u)
				{
					Assert::IsTrue(goNan.bandRingHits >= 1u,
						L"Frame 4 must hit cached bandRing_ entry (cleanSeq=12) while propagating hasNonFinite!");
				}

				// Poisoned cell (0, 0) must hard-close to exact receivedY passthrough (0.0 delta).
				for (int y = 0; y < cellPx; ++y)
				{
					for (int x = 0; x < cellPx; ++x)
					{
						Assert::AreEqual(curIso.at(x, y), nanOut.at(x, y), 0.0,
							L"Poisoned cell (0,0) must close to exact receivedY passthrough (0.0 diff)");
					}
				}

				// Non-vacuity + exact 0.0 blast-radius isolation on distant cells (cx >= 11 && cy >= 11 -> [176..352)^2):
				double maxDistantActive = 0.0;
				for (int y = 176; y < isoH; ++y)
				{
					for (int x = 176; x < isoW; ++x)
					{
						maxDistantActive = (std::max)(maxDistantActive, std::fabs(baseOut.at(x, y) - curIso.at(x, y)));
						Assert::AreEqual(baseOut.at(x, y), nanOut.at(x, y), 0.0,
							L"Distant cells outside filter+pool support must match finite baseline bit-for-bit (0.0 diff)");
					}
				}
				Assert::IsTrue(maxDistantActive > 0.5,
					L"Non-vacuity: paired finite band-ring baseline must actively repair distant cells by > 0.5 code");
			}
		}

		// -----------------------------------------------------------------
		// (6) PROD-9.2 (#10b) Standalone Optical Bokeh & Rack-Focus CPU vs GPU Parity (No External P11):
		// -----------------------------------------------------------------
		{
			TdV2Plane optScene(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					optScene.at(x, y) = 420.0 + ((x % 32 < 16) ? 140.0 : -140.0) + ((y % 32 < 16) ? 60.0 : -60.0);
			const TdV2Plane optMaster = BoxBlur3x3(optScene, 25); // sigma = 3.536 > kSigmaBase
			const TdV2Plane optPrev = AddZeroMeanUniformNoise(optMaster, 1.5, 4301u);
			const TdV2Plane optNext = AddZeroMeanUniformNoise(optMaster, 1.5, 4302u);
			TdV2Plane optCur = optMaster;
			std::mt19937 rngOpt(4303u);
			std::uniform_real_distribution<double> optNoise(-3.0, 3.0);
			for (double& v : optCur.v)
				v = 12.0 * std::round(v / 12.0) + optNoise(rngOpt);

			Config cfgBok = MakePreset(Preset::Reference, Mode::On);
			cfgBok.pixelBoundKappa = 2.5;
			cfgBok.bokehMode = BokehMode::Untouched;
			cfgBok.skipFineBandInBokeh = true;
			cfgBok.enableFocusStandInFeed = true;

			FrameProcessInput fBok;
			fBok.seq = 1u;
			fBok.receivedY = optCur;
			fBok.hasCleanSplit = true;
			fBok.cleanY = optCur;
			fBok.hasStepPrior = true;
			fBok.estimatedStepDelta = 12.0;
			fBok.p11FocusConfidence = nullptr;
			fBok.prevPeak.cleanPlane = &optPrev;
			fBok.prevPeak.motion = &stillMv;
			fBok.nextPeak.cleanPlane = &optNext;
			fBok.nextPeak.motion = &stillMv;

			TdV2ReferenceEngine cpuBok(cfgBok);
			const FrameProcessResult cpuBokRes = cpuBok.ProcessFrame(fBok);

			LumaGpuGuard gpuBok(gpu, cfgBok);
			ag.arena.BeginFrame();
			const GpuProcessResult gpuBokRes = gpuBok.eng.ProcessFrame(gpu, dispatch, fBok, &ag.arena);
			Assert::IsTrue(gpuBokRes.succeeded, L"Standalone optical bokeh GPU ProcessFrame failed");
			const double bokDiff = MaxAbsPlaneDiff(cpuBokRes.outputY, gpuBokRes.outputY);
			Assert::IsTrue(bokDiff <= 1e-3,
				WMsg("Standalone optical bokeh CPU vs GPU parity maxAbsDiff=%.6f exceeded 1e-3", bokDiff).c_str());
			Assert::IsTrue(MaxAbsPlaneDiff(optCur, gpuBokRes.outputY) > 0.5,
				L"Standalone optical bokeh GPU must actively repair L+M banding");

			// GPU rack-focus negative control (sharp refs vs blurred cur): CPU/GPU parity + direct tdMaps M/H veto check!
			const TdV2Plane sharpRefA = AddZeroMeanUniformNoise(optScene, 1.5, 4304u);
			const TdV2Plane sharpRefB = AddZeroMeanUniformNoise(optScene, 1.5, 4305u);
			FrameProcessInput fRackGpu = fBok;
			fRackGpu.prevPeak.cleanPlane = &sharpRefA;
			fRackGpu.nextPeak.cleanPlane = &sharpRefB;
			fRackGpu.estimatedStepDelta = 2.0;

			TdV2ReferenceEngine cpuRack(cfgBok);
			const FrameProcessResult cpuRackRes = cpuRack.ProcessFrame(fRackGpu);
			LumaGpuGuard gpuRack(gpu, cfgBok);
			ag.arena.BeginFrame();
			const GpuProcessResult gpuRackRes = gpuRack.eng.ProcessFrame(gpu, dispatch, fRackGpu, &ag.arena);
			Assert::IsTrue(gpuRackRes.succeeded, L"GPU rack-focus ProcessFrame failed");
			const double rackDiff = MaxAbsPlaneDiff(cpuRackRes.outputY, gpuRackRes.outputY);
			Assert::IsTrue(rackDiff <= 1e-3,
				WMsg("GPU rack-focus CPU vs GPU parity maxAbsDiff=%.6f exceeded 1e-3", rackDiff).c_str());
			Assert::IsTrue(cpuRackRes.focusVetoCells > 0u,
				L"CPU rack-focus negative control must engage focusVetoCells > 0");
			Assert::AreEqual(cpuRackRes.focusVetoCells, gpuRackRes.focusVetoCells,
				L"GPU rack-focus focusVetoCells must match CPU exactly");
			Assert::AreEqual(nCells, cpuRackRes.tdMaps.size(), L"CPU rack-focus tdMaps size mismatch");
			Assert::AreEqual(nCells, gpuRackRes.tdMaps.size(), L"GPU rack-focus tdMaps size mismatch");

			size_t gpuRackVetoedMhCells = 0u;
			for (size_t c = 0; c < nCells; ++c)
			{
				const unsigned cpuMask = static_cast<unsigned>(std::lround(cpuRackRes.tdMaps[c].f[TdMapsView::kBandMask]));
				const unsigned gpuMask = static_cast<unsigned>(std::lround(gpuRackRes.tdMaps[c].f[TdMapsView::kBandMask]));
				Assert::AreEqual(cpuMask, gpuMask, L"GPU rack-focus tdMaps kBandMask must match CPU on every cell");
				if ((gpuMask & (2u | 4u)) == 0u)
				{
					++gpuRackVetoedMhCells;
					Assert::AreEqual(0.0f, gpuRackRes.tdMaps[c].f[TdMapsView::kTrailConfidence1], 1e-6f,
						L"GPU rack-focus vetoed cell must have tdMaps W_M (kTrailConfidence1) == 0");
					for (int k = 0; k < 2; ++k)
					{
						Assert::AreEqual(0.0, cpuRackRes.lumaCellWeights[1][k][c], 1e-12,
							L"Rack-focus vetoed cell must have W_M == 0");
						Assert::AreEqual(0.0, cpuRackRes.lumaCellWeights[2][k][c], 1e-12,
							L"Rack-focus vetoed cell must have W_H == 0");
					}
				}
			}
			Assert::IsTrue(gpuRackVetoedMhCells >= gpuRackRes.focusVetoCells,
				L"Every rack-focus vetoed cell must force W_M == 0 and W_H == 0 in tdMaps");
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

		// Analytical Parseval M-band white-noise variance of Uniform[-4.5, +4.5] ownErr:
		//   Var(U[-a, a]) = a^2 / 3 = 6.75; M-band white-noise gain = ComputeBandWhiteNoiseGains().mid (~0.1059) -> ~0.715.
		const double analyticalVarM = (4.5 * 4.5 / 3.0) * ComputeBandWhiteNoiseGains().mid;
		const double uPerpM = EstimateOrthogonalBiPredResidual(c11M, c22M, c12M, 0.0, 1.0);
		Assert::IsTrue(uPerpM >= 0.5 * analyticalVarM && uPerpM <= 2.0 * analyticalVarM,
			WMsg("Orthogonal bi-prediction U_perp=%.4f outside analytical Parseval range [0.5x, 2x] of %.4f",
				uPerpM, analyticalVarM).c_str());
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
		// Exact MeanOfMiddle Q3 for n=10: indices floor(27/4)=6 (4.0) and ceil(27/4)=7 (5.0) -> 0.5*(4.0+5.0) = 4.5.
		Assert::AreEqual(0.0, medNegCtrl, 1e-12, L"Negative control: median collapses to 0.0 on 40%-active frame");
		Assert::AreEqual(4.5, ComputeActiveA2ePriorQ3(active40Pct), 1e-9,
			L"Q3 A2e prior must return exact MeanOfMiddle Q3 = 4.5 on 40%-active frame");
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
		Assert::IsTrue(chGainDb >= 1.0,
			WMsg("Standalone Chroma (chromaReuseLumaWeights=false) failed to recover bi-predicted C_12 < 0 valley: %+.3f dB", chGainDb).c_str());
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

		// #4: Score L+M deband gain directly on the L+M band reconstruction (H is intentionally untouched by W_H == 0,
		// so scoring on full Y mixes in un-blended H-band chatter; Wiener ceiling for 2 clean refs is 10*log10(3)=4.77 dB).
		const ActiveRect full = ActiveRect::Full(w, h);
		const ThreeBandPlanes mstBands = DecomposeActiveBands(bokehMaster, full, nullptr);
		const ThreeBandPlanes valBands = DecomposeActiveBands(bokehValley, full, nullptr);
		const ThreeBandPlanes outOnBands = DecomposeActiveBands(resOn.outputY, full, nullptr);
		TdV2Plane mstLm(w, h, 0.0), valLm(w, h, 0.0), outLm(w, h, 0.0);
		for (size_t i = 0; i < mstLm.v.size(); ++i)
		{
			mstLm.v[i] = mstBands.L.v[i] + mstBands.M.v[i];
			valLm.v[i] = valBands.L.v[i] + valBands.M.v[i];
			outLm.v[i] = outOnBands.L.v[i] + outOnBands.M.v[i];
		}
		const double debandGainLmDb = PlanePsnrDeltaDb(mstLm, valLm, outLm, 4, 4, w - 4, h - 4);
		Assert::IsTrue(debandGainLmDb >= 3.0,
			WMsg("L+M bands must repair smooth bokeh banding by >= +3.0 dB on L+M band while W_H==0, got %+.3f dB", debandGainLmDb).c_str());

		// Verify Stage A4-1 quantMidRmsBound: mild B-frame quantization softening (within 3-sigma M-band step RMS)
		// must NOT trigger false rack-focus veto, whereas genuine optical rack-focus blur (sigma = 4.0 > kSigmaBase = 2.5)
		// on a sharp M-band structured foreground DOES trigger focusChange!
		const TdV2Plane sharpScene = SampleRichMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane mildQuantSoft = BoxBlur3x3(sharpScene, 1);
		// Physical step-edge bar target (period 32 px: matches AnalyticalEdgeFocusRatio's 1D step-edge model!)
		// Sharp reference has F ~= 0.275 with strong M+D3 energy; Gaussian blur sigma = 4.0 > kSigmaBase crushes M
		// while preserving D3 (F ~= 0.060 < fDefocus, drop ~= 0.215 > F(0) - F(kSigmaBase)), triggering all cells!
		TdV2Plane rackSharpScene(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				rackSharpScene.at(x, y) = ((x % 32) < 16) ? 500.0 : 340.0;
		const auto rackBlurTaps = VpUnit::BandFromBase::Taps<double>(4.0, 3.0, true, 0.0);
		TdV2Plane genuineRackBlur(w, h, 0.0);
		VpUnit::BandFromBase::BlurTaps(rackSharpScene.v, genuineRackBlur.v, w, h, rackBlurTaps, VpUnit::BandFromBase::EdgeMode::Replicate);
		const ThreeBandPlanes sharpBands = DecomposeActiveBands(sharpScene, full, nullptr);
		const ThreeBandPlanes quantSoftBands = DecomposeActiveBands(mildQuantSoft, full, nullptr);
		const ThreeBandPlanes rackSharpBands = DecomposeActiveBands(rackSharpScene, full, nullptr);
		const ThreeBandPlanes rackBlurBands = DecomposeActiveBands(genuineRackBlur, full, nullptr);
		const std::vector<ThreeBandPlanes> refVec = { sharpBands };
		const std::vector<ThreeBandPlanes> rackRefVec = { rackSharpBands };

		const double largeStepTotalVar = (48.0 * 48.0) / 12.0; // Covers mild 1-pass quantization softening
		const std::vector<FocusCellInfo> focQuant = EvaluateFocusGuardStandIn(
			quantSoftBands, refVec, full, cw, ch, cellPx, 10, largeStepTotalVar, nullptr, nullptr);
		const std::vector<FocusCellInfo> focRack = EvaluateFocusGuardStandIn(
			rackBlurBands, rackRefVec, full, cw, ch, cellPx, 10, (2.0 * 2.0) / 12.0, nullptr, nullptr);

		size_t quantVetoes = 0, rackVetoes = 0;
		for (size_t i = 0; i < nCells; ++i)
		{
			if (focQuant[i].focusChange) ++quantVetoes;
			if (focRack[i].focusChange) ++rackVetoes;
		}
		Assert::AreEqual(static_cast<size_t>(0), quantVetoes, L"quantMidRmsBound must prevent false rack-focus vetoes under quantization blur");
		Assert::IsTrue(rackVetoes > 0u, L"Genuine optical rack-focus blur (sigma > kSigmaBase) must trigger focusChange veto");

		// PROD-9.2 (#10b): Standalone optical bokeh WITHOUT external p11FocusConfidence (p11FocusConfidence == nullptr,
		// explicitDefocusedCells == nullptr, bokehMode == Untouched, skipFineBandInBokeh == true):
		// Matched optically defocused background (both cur & refs blurred with sigma > kSigmaBase, cur quantized) MUST
		// fire W_H == 0 while allowing W_M > 0 and W_L > 0, and rack-focus negative control (sharp refs vs blurred cur)
		// MUST veto M and H!
		{
			TdV2Plane optScene(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					optScene.at(x, y) = 420.0 + ((x % 32 < 16) ? 140.0 : -140.0) + ((y % 32 < 16) ? 60.0 : -60.0);
			const TdV2Plane optBokehMaster = BoxBlur3x3(optScene, 25); // sigma = 3.536 > kSigmaBase (2.5)
			const TdV2Plane optBokehPrev = AddZeroMeanUniformNoise(optBokehMaster, 1.5, 6101u);
			const TdV2Plane optBokehNext = AddZeroMeanUniformNoise(optBokehMaster, 1.5, 6102u);
			TdV2Plane optBokehValley = optBokehMaster;
			std::mt19937 rngOpt(6103u);
			std::uniform_real_distribution<double> optNoise(-3.0, 3.0);
			for (double& v : optBokehValley.v)
				v = 12.0 * std::round(v / 12.0) + optNoise(rngOpt);

			Config cfgStandalone = MakePreset(Preset::Reference, Mode::On);
			cfgStandalone.pixelBoundKappa = 2.5;
			cfgStandalone.bokehMode = BokehMode::Untouched;
			cfgStandalone.skipFineBandInBokeh = true;
			cfgStandalone.enableFocusStandInFeed = true;

			FrameProcessInput fStand;
			fStand.seq = 1u;
			fStand.receivedY = optBokehValley;
			fStand.hasCleanSplit = true;
			fStand.cleanY = optBokehValley;
			fStand.hasStepPrior = true;
			fStand.estimatedStepDelta = 12.0;
			fStand.p11FocusConfidence = nullptr; // Explicitly standalone (no external P11)!
			fStand.prevPeak.cleanPlane = &optBokehPrev;
			fStand.prevPeak.motion = &stillMv;
			fStand.nextPeak.cleanPlane = &optBokehNext;
			fStand.nextPeak.motion = &stillMv;

			TdV2ReferenceEngine engStand(cfgStandalone);
			const FrameProcessResult rStand = engStand.ProcessFrame(fStand);

			double maxWhStand = 0.0, sumWmStand = 0.0, sumWlStand = 0.0;
			for (size_t c = 0; c < nCells; ++c)
			{
				for (int k = 0; k < 2; ++k)
				{
					maxWhStand = (std::max)(maxWhStand, rStand.lumaCellWeights[2][k][c]);
					sumWmStand += rStand.lumaCellWeights[1][k][c];
					sumWlStand += rStand.lumaCellWeights[0][k][c];
				}
			}
			Assert::AreEqual(0.0, maxWhStand, 1e-12, L"Standalone optical bokeh (no P11) must force W_H == 0");
			Assert::IsTrue(sumWlStand / nCells > 0.25 && sumWmStand / nCells > 0.10,
				WMsg("Standalone optical bokeh must keep L and M active: sumWL=%.3f sumWM=%.3f",
					sumWlStand / nCells, sumWmStand / nCells).c_str());

			// Negative control: rack-focus (sharp refs vs blurred cur) MUST veto M and H directly in weights & tdMaps!
			const TdV2Plane sharpRefA = AddZeroMeanUniformNoise(optScene, 1.5, 6104u);
			const TdV2Plane sharpRefB = AddZeroMeanUniformNoise(optScene, 1.5, 6105u);
			FrameProcessInput fRack = fStand;
			fRack.prevPeak.cleanPlane = &sharpRefA;
			fRack.nextPeak.cleanPlane = &sharpRefB;
			fRack.estimatedStepDelta = 2.0;
			TdV2ReferenceEngine engRack(cfgStandalone);
			const FrameProcessResult rRack = engRack.ProcessFrame(fRack);
			Assert::IsTrue(rRack.focusVetoCells > 0u,
				L"Negative control: rack-focus (sharp ref vs blurred cur) must engage focusVetoCells > 0");
			Assert::AreEqual(nCells, rRack.tdMaps.size(), L"Rack-focus tdMaps size mismatch");
			size_t rackVetoedMhCells = 0u;
			for (size_t c = 0; c < nCells; ++c)
			{
				const unsigned bMask = static_cast<unsigned>(std::lround(rRack.tdMaps[c].f[TdMapsView::kBandMask]));
				if ((bMask & (2u | 4u)) == 0u)
				{
					++rackVetoedMhCells;
					Assert::AreEqual(0.0f, rRack.tdMaps[c].f[TdMapsView::kTrailConfidence1], 1e-6f,
						L"Rack-focus vetoed cell must have tdMaps W_M (kTrailConfidence1) == 0");
					for (int k = 0; k < 2; ++k)
					{
						Assert::AreEqual(0.0, rRack.lumaCellWeights[1][k][c], 1e-12,
							L"Rack-focus vetoed cell must force W_M == 0");
						Assert::AreEqual(0.0, rRack.lumaCellWeights[2][k][c], 1e-12,
							L"Rack-focus vetoed cell must force W_H == 0");
					}
				}
			}
			Assert::IsTrue(rackVetoedMhCells >= rRack.focusVetoCells,
				L"Every rack-focus vetoed cell must have W_M == 0 and W_H == 0 directly in lumaCellWeights and tdMaps");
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

		// Same-input negative control: naive temporal average of raw grainy frames wipes film grain by ~1/sqrt(3)!
		TdV2Plane naiveGrainWipe(w, h, 0.0);
		TdV2Plane naiveClean(w, h, 0.0);
		TdV2Plane foreignGrainAvg(w, h, 0.0);
		for (size_t i = 0; i < naiveGrainWipe.v.size(); ++i)
		{
			naiveGrainWipe.v[i] = (recGrainy.v[i] + prevRaw.v[i] + nextRaw.v[i]) / 3.0;
			naiveClean.v[i] = (cleanValley.v[i] + prevPeak.v[i] + nextPeak.v[i]) / 3.0;
			foreignGrainAvg.v[i] = 0.5 * (prevGrain.v[i] + nextGrain.v[i]);
		}

		// #5: Measure own-grain vs foreign-grain transfer on the fine (H) band via authoritative EvaluateGrainTransfer
		// against each path's grain-free baseline (cleanValley.H for TD v2 where Layer 2/3 sets W_H ~ 0,
		// and naiveClean.H for the naive 3-frame average), isolating fine film-grain retention cleanly from
		// coding-damage residual (cleanValley - master) and L/M-band lawful repair.
		// Theoretical naive 3-frame average has betaOwn = 1/3 = 0.333 (< 0.45) and betaForeign = 2/3 = 0.667 (> 0.55),
		// whereas TD v2 preserves own fine film grain betaOwn >= 0.98 with |betaForeign| <= 0.05!
		const ActiveRect fullActive = { 0, 0, w, h };
		const ThreeBandPlanes cleanValleyB = DecomposeActiveBands(cleanValley, fullActive);
		const ThreeBandPlanes naiveCleanB = DecomposeActiveBands(naiveClean, fullActive);
		const ThreeBandPlanes ownGrainB = DecomposeActiveBands(ownGrain, fullActive);
		const ThreeBandPlanes foreignGrainB = DecomposeActiveBands(foreignGrainAvg, fullActive);
		const ThreeBandPlanes resGrainB = DecomposeActiveBands(resGrain.outputY, fullActive);
		const ThreeBandPlanes naiveGrainB = DecomposeActiveBands(naiveGrainWipe, fullActive);
		const GrainTransferReport repPass4 = EvaluateGrainTransfer(
			cleanValleyB.H.v.data(), ownGrainB.H.v.data(), foreignGrainB.H.v.data(), resGrainB.H.v.data(), ownGrain.v.size());
		const GrainTransferReport repNaive = EvaluateGrainTransfer(
			naiveCleanB.H.v.data(), ownGrainB.H.v.data(), foreignGrainB.H.v.data(), naiveGrainB.H.v.data(), ownGrain.v.size());
		Assert::IsTrue(repPass4.valid && repNaive.valid, L"EvaluateGrainTransfer must succeed on finite grain planes");
		Assert::IsTrue(repNaive.betaOwn < 0.45 && repNaive.betaForeign > 0.55,
			WMsg("Negative control sanity failed: naive 3-frame average must wipe own grain (~0.33) & pull foreign (~0.67), got betaOwn=%.3f betaForeign=%.3f",
				repNaive.betaOwn, repNaive.betaForeign).c_str());
		Assert::IsTrue(repPass4.betaOwn >= 0.98 && std::fabs(repPass4.betaForeign) <= 0.05,
			WMsg("Pass 4 must preserve own grain betaOwn >= 0.98 with |betaForeign| <= 0.05, got betaOwn=%.4f betaForeign=%.4f",
				repPass4.betaOwn, repPass4.betaForeign).c_str());
	}

	// =========================================================================
	// 5. Per-Pixel 3x3 P7/P9 Camera Homography Warp on Camera Cells:
	//    2% Zoom + 1.5 deg Rotation Cuts Corner Error vs Flat Translation
	//    Negative Control, Preserves Object MV, and Fails Closed on Singular/NaN
	// =========================================================================
	TEST_METHOD(Pass4_CameraHomography3x3_ZoomAndRotation_CutsCornerErrorVsTranslation)
	{
		using namespace TdV2Pass4RedNs;
		constexpr int w = 96, h = 64, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		double hMat[9] = {};
		BuildZoomRotateHomography(0.5 * w, 0.5 * h, 1.02, 1.5 * kPi / 180.0, hMat);
		const Homography3x3 camH = Homography3x3::FromRowMajor9(hMat, true);

		// Reference peak is the crisp canonical scene; current master is warped from refPeak via exact camH on
		// Camera cells AND via pure translation (+1.0, -0.5) (speed = 1.118 < kFastObjectCutoffPx = 2.0) on
		// foreground Object cell (cx=2, cy=1) so the object is genuinely blendable!
		const TdV2Plane refScene = SampleRichMasterGrid(w, h, 0.0, 0.0);
		TdV2Plane curMaster(w, h, 0.0);
		CellMotionField mf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t ci = static_cast<size_t>(cy * cw + cx);
				if (cx == 2 && cy == 1)
				{
					mf.cls[ci] = RegionMotionClass::Object;
					mf.vx[ci] = 1.0;
					mf.vy[ci] = -0.5;
				}
				else
				{
					// Populate flat cell-center translation vector (for the non-homography negative control!)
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
			const int cy = y / cellPx;
			for (int x = 0; x < w; ++x)
			{
				const int cx = x / cellPx;
				if (cx == 2 && cy == 1)
				{
					curMaster.at(x, y) = EvalRichMaster(static_cast<double>(x) + 1.0, static_cast<double>(y) - 0.5, w);
				}
				else
				{
					double sx = 0.0, sy = 0.0;
					camH.Project(static_cast<double>(x), static_cast<double>(y), sx, sy);
					curMaster.at(x, y) = EvalRichMaster(sx, sy, w);
				}
			}
		}
		// Sample refPeak analytically on integer grid; degrade curMaster into valley:
		const TdV2Plane prevPeak = AddZeroMeanUniformNoise(refScene, 1.0, 8001u);
		const TdV2Plane nextPeak = AddZeroMeanUniformNoise(refScene, 1.0, 8002u);
		const TdV2Plane curValley = AddZeroMeanUniformNoise(BoxBlur3x3(curMaster, 1), 12.0, 8003u);

		// Subtest (A): Affine zoom + rotation vs block-constant translation (enableSmoothWarpVectors = false):
		// Piecewise-constant block MV leaves O(cellPx * theta) displacement error at corners, whereas exact camH has 0.
		Config cfgBlock = MakePreset(Preset::Reference, Mode::On);
		cfgBlock.pixelBoundKappa = 2.5;
		cfgBlock.enableSmoothWarpVectors = false;

		FrameProcessInput fHomog;
		fHomog.seq = 1u;
		fHomog.receivedY = curValley;
		fHomog.hasCleanSplit = true;
		fHomog.cleanY = curValley;
		fHomog.hasStepPrior = true;
		fHomog.estimatedStepDelta = 12.0;
		fHomog.prevPeak.cleanPlane = &prevPeak;
		fHomog.prevPeak.motion = &mf;
		fHomog.prevPeak.SetCameraHomography(hMat, true);
		fHomog.nextPeak.cleanPlane = &nextPeak;
		fHomog.nextPeak.motion = &mf;
		fHomog.nextPeak.SetCameraHomography(hMat, true);

		// Same-input negative control: block-constant cell-center translation (hasCameraHomography = false)
		FrameProcessInput fFlatNegCtrl = fHomog;
		fFlatNegCtrl.prevPeak.cameraHomography.valid = false;
		fFlatNegCtrl.prevPeak.hasCameraHomography = false;
		fFlatNegCtrl.nextPeak.cameraHomography.valid = false;
		fFlatNegCtrl.nextPeak.hasCameraHomography = false;

		TdV2ReferenceEngine engH(cfgBlock), engFlat(cfgBlock);
		const FrameProcessResult resH = engH.ProcessFrame(fHomog);
		const FrameProcessResult resFlat = engFlat.ProcessFrame(fFlatNegCtrl);

		const double cornerMseHomog = 0.5 * (
			PlaneMseRegion(curMaster, resH.outputY, 4, 4, 24, 20) +
			PlaneMseRegion(curMaster, resH.outputY, w - 24, h - 20, w - 4, h - 4));
		const double cornerMseFlat = 0.5 * (
			PlaneMseRegion(curMaster, resFlat.outputY, 4, 4, 24, 20) +
			PlaneMseRegion(curMaster, resFlat.outputY, w - 24, h - 20, w - 4, h - 4));
		Assert::IsTrue(cornerMseHomog < 0.50 * cornerMseFlat,
			WMsg("3x3 Camera Homography must cut affine corner MSE below 0.50x block-constant control: mseHomog=%.3f mseFlat=%.3f",
				cornerMseHomog, cornerMseFlat).c_str());

		// Verify Object cell (cx=2, cy=1 -> x in [34, 46), y in [18, 30)) was NOT overridden by Camera homography:
		const double objMseHomog = PlaneMseRegion(curMaster, resH.outputY, 34, 18, 46, 30);
		const double objMseRec = PlaneMseRegion(curMaster, curValley, 34, 18, 46, 30);
		Assert::IsTrue(objMseHomog < objMseRec,
			WMsg("Foreground Object cell (speed 1.12 < 2.0) must recover using its own MV: objMse=%.3f vs rec=%.3f",
				objMseHomog, objMseRec).c_str());

		// Subtest (B): Genuine projective perspective tilt (h6 = 9.0e-4, h7 = -6.0e-4; |w - 1| <= 0.09, ~0.23 px intra-cell
		// projective curvature) vs bilinear MV interpolation (enableSmoothWarpVectors = true): bilinear interpolation is exact
		// for affine maps but incurs O(h6 * L^2) projective curvature error on perspective tilt!
		{
			const double hProj[9] = {
				1.005, -0.008, 0.25,
				0.008,  1.005, -0.20,
				9.0e-4, -6.0e-4, 1.0
			};
			const Homography3x3 projH = Homography3x3::FromRowMajor9(hProj, true);
			TdV2Plane projMaster(w, h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					double sx = 0.0, sy = 0.0;
					projH.Project(static_cast<double>(x), static_cast<double>(y), sx, sy);
					projMaster.at(x, y) = EvalRichMaster(sx, sy, w);
				}
			}
			CellMotionField mfProj = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Camera);
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t ci = static_cast<size_t>(cy * cw + cx);
					const double ccx = (static_cast<double>(cx) + 0.5) * cellPx - 0.5;
					const double ccy = (static_cast<double>(cy) + 0.5) * cellPx - 0.5;
					double sx = ccx, sy = ccy;
					projH.Project(ccx, ccy, sx, sy);
					mfProj.vx[ci] = sx - ccx;
					mfProj.vy[ci] = sy - ccy;
					mfProj.camVx[ci] = mfProj.vx[ci];
					mfProj.camVy[ci] = mfProj.vy[ci];
				}
			}
			const TdV2Plane projValley = AddZeroMeanUniformNoise(BoxBlur3x3(projMaster, 1), 12.0, 8013u);
			Config cfgSmooth = MakePreset(Preset::Reference, Mode::On);
			cfgSmooth.pixelBoundKappa = 2.5;
			cfgSmooth.enableSmoothWarpVectors = true;

			FrameProcessInput fProjH = fHomog;
			fProjH.receivedY = projValley;
			fProjH.cleanY = projValley;
			fProjH.prevPeak.motion = &mfProj;
			fProjH.prevPeak.SetCameraHomography(hProj, true);
			fProjH.nextPeak.motion = &mfProj;
			fProjH.nextPeak.SetCameraHomography(hProj, true);

			FrameProcessInput fProjBilin = fProjH;
			fProjBilin.prevPeak.cameraHomography.valid = false;
			fProjBilin.prevPeak.hasCameraHomography = false;
			fProjBilin.nextPeak.cameraHomography.valid = false;
			fProjBilin.nextPeak.hasCameraHomography = false;

			TdV2ReferenceEngine engProjH(cfgSmooth), engProjBilin(cfgSmooth);
			const FrameProcessResult resProjH = engProjH.ProcessFrame(fProjH);
			const FrameProcessResult resProjBilin = engProjBilin.ProcessFrame(fProjBilin);

			const double projMseH = PlaneMseRegion(projMaster, resProjH.outputY, 4, 4, w - 4, h - 4);
			const double projMseBilin = PlaneMseRegion(projMaster, resProjBilin.outputY, 4, 4, w - 4, h - 4);
			Assert::IsTrue(projMseH <= 0.85 * projMseBilin,
				WMsg("Projective homography (h6,h7 != 0) must beat smooth bilinear MV interpolation: mseH=%.3f mseBilin=%.3f",
					projMseH, projMseBilin).c_str());
		}

		// Singular denominator (|w| <= 1e-6) & NaN homography (with hasCameraHomography = true!) must fail closed visibly:
		Config cfg = cfgBlock;
		double nanH[9] = { std::numeric_limits<double>::quiet_NaN(), 0, 0, 0, 1, 0, 0, 0, 1 };
		FrameProcessInput fNanH = fHomog;
		fNanH.prevPeak.cameraHomography = Homography3x3::FromRowMajor9(nanH, true);
		fNanH.prevPeak.hasCameraHomography = true; // Explicit alias set alongside NaN matrix!
		StandInRegistry siNan;
		TdV2ReferenceEngine engNan(cfg);
		const FrameProcessResult resNan = engNan.ProcessFrame(fNanH, &siNan);
		for (double v : resNan.outputY.v)
			Assert::IsTrue(std::isfinite(v), L"NaN cameraHomography leaked non-finite output pixel!");
		Assert::IsTrue(resNan.nonFiniteCells > 0u && siNan.IsActive(StandInKind::NonFiniteClosure),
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
		QualityPattern::FrameRoleDetector detP5(2, fCfg);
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
		QualityPattern::FrameRoleDetector det35(2, fCfg);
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
		QualityPattern::FrameRoleDetector detSpurious(2, fCfg);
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
		ctx.AssertReady();
		RunPass4GpuParityAndSafetySuite(ctx.gpu, ctx.dispatch);
		ctx.AssertCleanLog("Pass4_CpuVsGpuWarp_Parity_VramAccounting_AndBandRingNanSafety");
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
		hw.AssertCleanLog("Pass4_CpuVsGpuHardware3050Ti_ParityAndVram");
	}

	// =========================================================================
	// 9. Rule-3 Synthetic Physics Tests for Section 2 (Zero Clip-Fitting, With Negative Controls)
	// =========================================================================
	TEST_METHOD(CrossGopQpRamp_CleanerThanPeakK1_HilbertBoundAndEpochIsolation)
	{
		using namespace TdV2;
		const double qFloorM = (DepthScale(8) * DepthScale(8) / 12.0) * ComputeBandWhiteNoiseGains().mid;
		// Pooled 3x3 Stage-2B M-band effective sample count (9 * 256 = 2304 raw pixels).
		const double nEffM = EffectiveSamplesForBand(1, 9.0 * 256.0);

		// Analytical Hilbert cap check: cleaner current (U0=0.10) vs noisier peak (V1=1.20) + retained grain.
		const double sTex = 4.0;
		const double u0 = 0.10;
		const double v1 = 1.20;
		const double gM = 0.25;
		const double curE = sTex + u0 + gM;
		const double refE = sTex + v1 + gM;
		const double ownCkk = u0 + v1 + 2.0 * gM;
		const double cHilb = ComputeHilbertInnerProductCap(curE, refE, ownCkk, ownCkk, gM, 1.0, nEffM, qFloorM);
		// Protected: cHilb stays tight near U0 (zero V1 leakage), well below raw C_kk.
		Assert::IsTrue(cHilb < 0.45 * ownCkk, L"cHilbert must block V1 leakage on cleaner-than-peak K=1");
		Assert::IsTrue(cHilb / (ownCkk + 1e-12) <= 0.40, L"Resulting K=1 weight must stay <= 0.40");

		// Negative control (b): genuine RDO-attenuated K=1 valley (alpha=0.40 on structured texture S=10.0, dead-zone U0=0.10)
		// satisfies D_deb = alpha*S = 4.0 > eCur = 1.70 and retains high cRdo restoration weight.
		const double sRdo = 10.0;
		const double alphaVal = 0.40;
		const double curEBlur = alphaVal * alphaVal * sRdo + 0.10 + gM;
		const double refESharp = sRdo + 0.05 + gM;
		const double ownCkkBlur = (1.0 - alphaVal) * (1.0 - alphaVal) * sRdo + 0.10 + 0.05 + 2.0 * gM;
		const double cHilbBlur = ComputeHilbertInnerProductCap(curEBlur, refESharp, ownCkkBlur, ownCkkBlur, gM, 1.0, nEffM, qFloorM);
		Assert::IsTrue(cHilbBlur / ((ownCkkBlur - 2.0 * gM) + 1e-12) >= 0.75, L"Genuine blurred K=1 valley must preserve high restoration weight");

		// GOP-epoch isolation: 6 pre-ramp high-QP entries in GOP-1 must NOT outvote 2 post-ramp low-QP entries in GOP-2.
		A2ePriorHistory hist;
		EmpiricalOwnErrorPrior hiPrior, loPrior, emptyPrior;
		hiPrior.valid = true;
		loPrior.valid = true;
		for (int b = 0; b < 3; ++b)
		{
			for (int ac = 0; ac < kA2eActivityClasses; ++ac)
			{
				hiPrior.U[b][ac] = 1.00;
				hiPrior.cellCount[b][ac] = 32;
				loPrior.U[b][ac] = 0.12;
				loPrior.cellCount[b][ac] = 32;
			}
		}
		for (int i = 0; i < 6; ++i)
			hist.ApplyCapAndRecord(hiPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
		// Confirmed Peak advances GOP epoch
		hist.ApplyCapAndRecord(emptyPrior, QualityPattern::FrameRole::Peak, 60.0, false, false);
		for (int i = 0; i < 2; ++i)
			hist.ApplyCapAndRecord(loPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
		const EmpiricalOwnErrorPrior heldGop2 = hist.ApplyCapAndRecord(emptyPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
		Assert::IsTrue(heldGop2.valid && heldGop2.heldFromHistory, L"K=1 hold must remain valid in GOP-2");
		Assert::IsTrue(heldGop2.ForBandClass(1, 1) <= 0.20, L"GOP-2 hold must reflect post-ramp GOP-2 prior (not stale GOP-1 1.00)");
	}

	TEST_METHOD(DistantNoisyAnchor_BiPredExcessNoiseDebiasing_PreservesRegimeBNegC12)
	{
		using namespace TdV2;
		const double nEffM = EffectiveSamplesForBand(1, 256.0);
		// (1) Distant noisy non-encoder anchor (V1 >> U0, S ~= 0 => D_deb <= E_cur): excess noise stripped cleanly.
		const double curEDark = 0.20;
		const double refENoisy = 5.00;
		const double ownCkkNoisy = curEDark + refENoisy;
		const double vExNoisy = ComputeNonSharperExcessRefNoise(curEDark, refENoisy, ownCkkNoisy, 0.0, 1.0, nEffM);
		Assert::IsTrue(vExNoisy > 2.5, L"Distant noisy dark anchor must strip excess V1 - U0");

		// (2) Sharp-peak RegimeB / Pass4_BiPredSignInversion control (alpha = 0.4, S = 10.0, D_deb > E_cur):
		//     excess noise MUST be identically 0.0 so sharp-peak signal recovery is 100% untouched!
		const double sSharp = 10.0;
		const double alphaS = 0.4;
		const double curESharp = alphaS * alphaS * sSharp + 0.05;
		const double refESharp = sSharp + 0.02;
		const double ownCkkSharp = (1.0 - alphaS) * (1.0 - alphaS) * sSharp + 0.07;
		const double vExSharp = ComputeNonSharperExcessRefNoise(curESharp, refESharp, ownCkkSharp, 0.0, 1.0, nEffM);
		Assert::AreEqual(0.0, vExSharp, 1e-12, L"Sharp peak must have identically 0.0 excess-noise subtraction");
	}

	TEST_METHOD(HeavyDarkGrain_CoherentAlignedSharpness_PeakRecallAndZeroFalsePeaks)
	{
		using namespace TdV2;
		const size_t N = 64;
		// 75% shadow cells (pure uncorrelated grain/quant noise: ownCkk = cm + pm => dotRaw == 0)
		// 25% textured foreground cells (true peak 96% detail vs valley 62% detail, high phase coherence)
		std::vector<double> curM(N, 0.15), curH(N, 0.25), prevM(N, 0.35), prevH(N, 0.55);
		std::vector<double> ownDiffM(N, 0.50), ownDiffH(N, 0.80); // shadow: dotRaw = 0.5*(cm+pm-ownDiff) == 0
		std::vector<double> vx(N, 0.0), vy(N, 0.0);
		std::vector<uint8_t> valid(N, 1u);
		for (size_t i = 0; i < N / 4; ++i)
		{
			curM[i] = 4.0; curH[i] = 3.0;
			prevM[i] = 1.6; prevH[i] = 1.2;
			ownDiffM[i] = 0.6; ownDiffH[i] = 0.5; // coherent foreground
		}
		// Protected: with 2-sigma raw post-warp coherence gate, shadow cells are rejected and true peak has r_t > +0.5
		const AlignedSharpnessSummary prot = MeasureAlignedSharpnessFromCellEnergies(
			curM, curH, prevM, prevH, vx, vy, valid, nullptr, nullptr, 8,
			0.0, 0.0, nullptr, nullptr, nullptr, nullptr, nullptr, 0.0,
			false, &ownDiffM, &ownDiffH, nullptr);
		Assert::IsTrue(prot.trustedCellCount == N / 4, L"Coherence gate must exclude all 75% incoherent shadow grain cells");
		Assert::IsTrue(prot.relativeSharpnessR > 0.5, L"True peak must yield positive relativeSharpnessR under heavy dark grain");

		// Unprotected negative control: bypassing coherence gate lets 75% shadow valley-QP cells invert r_t < 0
		const AlignedSharpnessSummary unprot = MeasureAlignedSharpnessFromCellEnergies(
			curM, curH, prevM, prevH, vx, vy, valid, nullptr, nullptr, 8);
		Assert::IsTrue(unprot.relativeSharpnessR < 0.0, L"Unprotected negative control must invert r_t < 0 on 75% dark shadow");
	}

	// =========================================================================
	// 10. Phase 3 Axis-A (Motion) & Axis-B (Detail) Synthetic Physics Tests (With Negative Controls)
	// =========================================================================
	TEST_METHOD(Phase3_T1_Bimodal4CornerMapWarp_EliminatesMidpointGhostVelocity)
	{
		const double vx4[4] = { 0.0, 8.0, 0.0, 8.0 };
		const double vy4[4] = { 0.0, 0.0, 0.0, 0.0 };
		const double beta4[4] = { 0.30, 0.20, 0.30, 0.20 };
		const double naiveVx = beta4[0] * vx4[0] + beta4[1] * vx4[1] + beta4[2] * vx4[2] + beta4[3] * vx4[3];
		Assert::IsTrue(naiveVx > 2.5, L"Negative control must produce phantom midpoint velocity");

		const auto selStatic = TdV2::SelectBimodal4CornerMv(vx4, vy4, beta4, nullptr);
		Assert::IsTrue(selStatic.bimodalSplit);
		Assert::AreEqual(0.0, selStatic.vx, 1e-6);

		const double photoErr[4] = { 45.0, 1.2, 45.0, 1.2 };
		const auto selMover = TdV2::SelectBimodal4CornerMv(vx4, vy4, beta4, photoErr);
		Assert::IsTrue(selMover.bimodalSplit);
		Assert::AreEqual(8.0, selMover.vx, 1e-6);
	}

	TEST_METHOD(Phase3_T2_DiscreteParsevalAnalyticEnvelope_ClosesAntiPhaseZeroCrossingLeak)
	{
		Assert::AreEqual(0.147870, TdV2::ComputeDiscreteCarrierWavenumberSq(0, 0.0), 1e-6);
		Assert::AreEqual(0.859427, TdV2::ComputeDiscreteCarrierWavenumberSq(1, 0.0), 1e-6);
		Assert::AreEqual(1.018120, TdV2::ComputeDiscreteCarrierWavenumberSq(2, 0.0), 1e-6);
		Assert::AreEqual(1.060098, TdV2::ComputeDiscreteCarrierWavenumberSq(2, 0.5), 1e-6);

		const double d = 0.0, gx = 20.0, gy = 0.0;
		const double omegaSqM = TdV2::ComputeDiscreteCarrierWavenumberSq(1, 0.0);
		Assert::AreEqual(0.0, d * d, 1e-12, L"Negative control: point-difference d^2 vanishes at zero crossing");
		const double envE = TdV2::ComputeAnalyticEnvelopeEnergy(d, gx, gy, omegaSqM);
		Assert::IsTrue(envE > 200.0, L"Analytic envelope must trap anti-phase zero-crossing energy");
	}

	TEST_METHOD(Phase3_T3_MotionDecoupledNullDiagC_And_T4_MinPeakDisocclusionVoter)
	{
		const double dNull = TdV2::ComputeMotionDecoupledNullDiagC(1.2, 0.4, 0.85, 0.15);
		Assert::AreEqual(1.2 + 0.85 * 0.4 + 0.15, dNull, 1e-12);
		const double rawInflatedCkk = 120.0;
		Assert::IsTrue((std::min)(rawInflatedCkk, dNull) < 2.0, L"Motion-decoupled H0 bound resists sub-block outlier inflation");

		// T4: One matching disoccluded local peak (dLoc0 = 1.5) + one occluded local peak (dLoc1 = 42.0) vs stale carry (dCarry = 38.0).
		// Negative control (legacy max across local peaks): max(1.5, 42.0) = 42.0 >= 38.0 -> fails to detect stale carry!
		const double dLoc0 = 1.5, dLoc1 = 42.0, dCarry = 38.0;
		const double legacyMaxLocal = (std::max)(dLoc0, dLoc1);
		const double minLocalWitness = (std::min)(dLoc0, dLoc1);
		Assert::IsFalse(dCarry > 2.0 * legacyMaxLocal, L"Negative control: max-peak voter masked by single occluded peak");
		Assert::IsTrue(dCarry > 2.0 * minLocalWitness, L"Protected min-peak voter witnesses disocclusion against stale carry");
	}

	TEST_METHOD(Phase3_AxisB_WarpDebiasedDeficit_IsoContourClamp_SoftFace_SparsityKappa_And_LmOnlyGain)
	{
		// (1) Dead-zone-safe warp-debiased Parseval deficit at curE == 0 (RDO wipe) vs legacy zero-collapse negative control
		const double legacyZeroCtrl = TdV2::EstimateAsymmetricParsevalDeficitC(0.0, 36.0, 0.0, 1.0, 1.0, 1.0, 0.64);
		Assert::AreEqual(0.0, legacyZeroCtrl, 1e-12, L"Negative control: legacy M1B deficit collapses to 0 when curE==0");
		const double dE = TdV2::ComputeWarpDebiasedParsevalDeficitC(0.0, 36.0, 36.0, 0.0, 1.0, 64.0, 0.64);
		Assert::IsTrue(dE > 30.0 && dE <= 36.01, L"Dead-zone-safe deficit must recover wiped RDO detail");
		Assert::AreEqual(0.0, TdV2::ComputeWarpDebiasedParsevalDeficitC(60.0, 36.0, 4.0, 0.0, 1.0, 64.0, 0.64), 1e-12);

		// (2) Iso-contour 3-sigma Samuelson clamp on 100 | 200 vertical step edge vs isotropic negative control
		const double step3x3[9] = {
			100.0, 200.0, 200.0,
			100.0, 200.0, 200.0,
			100.0, 200.0, 200.0
		};
		double isoMean = 0.0; for (double v : step3x3) isoMean += v; isoMean /= 9.0;
		double isoVar = 0.0; for (double v : step3x3) isoVar += (v - isoMean) * (v - isoMean); isoVar /= 9.0;
		const double isoNegCtrl = TdV2::SoftClampToNeighborhood3Sigma(130.0, isoMean, std::sqrt(isoVar));
		Assert::IsTrue(isoNegCtrl < 175.0, L"Negative control: isotropic 3x3 clamp permits cross-edge halo");
		const double clamped = TdV2::SoftClampToIsoContour3Sigma(130.0, step3x3, 100.0, 0.0, 1.0);
		Assert::IsTrue(clamped > 195.0, L"Iso-contour clamp must block across-edge halo leakage (>195.0)");

		const double flat3x3[9] = { 0, 0, 0, 0, 0, 0, 0, 0, 0 };
		Assert::AreEqual(8.0, TdV2::SoftClampToIsoContour3Sigma(8.0, flat3x3, 0.0, 0.0, 16.0), 1e-6);

		// (3) Motion-gated soft FaceMask band weight & measured-sparsity supremum kappa
		Assert::AreEqual(0.0, TdV2::ComputeSoftFaceBandWeight(1.0, 0, 0.0, 0.0), 1e-9);
		Assert::AreEqual(1.0, TdV2::ComputeSoftFaceBandWeight(1.0, 1, 0.0, 0.0), 1e-9);
		Assert::AreEqual(0.0, TdV2::ComputeSoftFaceBandWeight(1.0, 2, 0.25, 0.10), 1e-9);
		const double kFlat = TdV2::ComputeMeasuredSparsityKappa(0.10, 1.0, 0.0);
		const double kEdge = TdV2::ComputeMeasuredSparsityKappa(0.10, 1.0, 1.0);
		Assert::AreEqual(1.0, kFlat, 1e-9);
		Assert::IsTrue(kEdge > kFlat && kEdge <= 3.0);

		// (4) End-to-end RealTime L+M-only restoration gain >= +1.2 dB preserved with two independent peaks!
		const int w = 64, h = 64;
		TdV2::TdV2Plane cleanPeak(w, h), pk1(w, h), pk2(w, h), blurredCur(w, h);
		std::mt19937 rngLm(4242u);
		std::normal_distribution<double> pkNoise(0.0, 0.35);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double m = 512.0 + 52.0 * std::sin(0.45 * x) * std::cos(0.40 * y);
				cleanPeak.at(x, y) = m;
				pk1.at(x, y) = m + pkNoise(rngLm);
				pk2.at(x, y) = m + pkNoise(rngLm);
				blurredCur.at(x, y) = 512.0 + 16.0 * std::sin(0.45 * x) * std::cos(0.40 * y);
			}
		}
		const TdV2::CellMotionField stillMv = TdV2::CellMotionField::Uniform(4, 4, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);
		TdV2::Config rtCfg = TdV2::MakePreset(TdV2::Preset::RealTime, TdV2::Mode::On);
		rtCfg.realTimeLmOnly = true;
		rtCfg.pixelBoundKappa = 2.0;
		TdV2::FrameProcessInput in{};
		in.seq = 1;
		in.receivedY = blurredCur;
		in.hasCleanSplit = true;
		in.cleanY = blurredCur;
		in.prevPeak.cleanPlane = &pk1;
		in.prevPeak.motion = &stillMv;
		in.nextPeak.cleanPlane = &pk2;
		in.nextPeak.motion = &stillMv;
		const TdV2::FrameProcessResult outRt = TdV2::TdV2ReferenceEngine(rtCfg).ProcessFrame(in);
		double mseIn = 0.0, mseOut = 0.0;
		for (size_t i = 0; i < cleanPeak.v.size(); ++i)
		{
			const double d0 = blurredCur.v[i] - cleanPeak.v[i];
			const double d1 = outRt.outputY.v[i] - cleanPeak.v[i];
			mseIn += d0 * d0;
			mseOut += d1 * d1;
		}
		double psnrIn = 0.0, psnrOut = 0.0;
		TdV2::ComputePsnrDb(mseIn / cleanPeak.v.size(), 1023.0, psnrIn);
		TdV2::ComputePsnrDb(mseOut / cleanPeak.v.size(), 1023.0, psnrOut);
		Assert::IsTrue(psnrOut - psnrIn >= 1.2, L"RealTime L+M-only PSNR restoration must remain >= +1.2 dB");
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(Phase2C_K2NoisyAnchorTieBreak_And_K1PooledHilbertCap_WithNegativeControls)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Phase2C_K2NoisyAnchorTieBreak_And_K1PooledHilbertCap_WithNegativeControls)
	{
		using namespace TdV2;
		using namespace TdV2::Gpu;
		using namespace TdV2Pass4RedNs;

		const int w = 64, h = 64;
		const int cw = w / kCanonicalBlockPx;
		const int ch = h / kCanonicalBlockPx;
		const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		auto makeMidTexture = [&](double amp) -> TdV2Plane
		{
			TdV2Plane p(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					p.at(x, y) = 512.0 + amp * std::sin(0.45 * x) * std::cos(0.40 * y);
			return p;
		};
		auto maxAbsDiff = [](const TdV2Plane& a, const TdV2Plane& b) -> double
		{
			double m = 0.0;
			for (size_t i = 0; i < a.v.size(); ++i)
				m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
			return m;
		};

		WarpContext wctx;
		wctx.AssertReady();

		// -----------------------------------------------------------------
		// Part (a): K=2 symmetric cIvSeSq tie-break (min C_kk) + blurry-ref negative control
		// -----------------------------------------------------------------
		{
			Config cfg = MakePreset(Preset::RealTime, Mode::On);
			cfg.sourceBits = 10;
			cfg.realTimeLmOnly = false;
			cfg.enableA2eEmpiricalPrior = true;
			cfg.enableEmpiricalBayesShrinkage = true;
			cfg.enableAsymmetricBlindC = false;

			ArenaGuard ag(wctx.gpu);
			Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(wctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));

			const TdV2Plane cleanSig = makeMidTexture(40.0);
			TdV2Plane noisyPrev(w, h, 0.0);
			TdV2Plane cleanNext(w, h, 0.0);
			std::mt19937 rngA(20261214u);
			std::normal_distribution<double> nPrev(0.0, 22.0);
			std::normal_distribution<double> nNext(0.0, 1.0);
			for (size_t i = 0; i < cleanSig.v.size(); ++i)
			{
				const double e0 = nPrev(rngA);
				noisyPrev.v[i] = cleanSig.v[i] + e0;
				// Slight opposite-sign correlation so C_01 < 0 triggers betaBiPred > 0 while C_11 << C_00!
				cleanNext.v[i] = cleanSig.v[i] - 0.15 * e0 + nNext(rngA);
			}

			FrameProcessInput inA{};
			inA.seq = 1;
			inA.receivedY = cleanSig;
			inA.hasCleanSplit = true;
			inA.cleanY = cleanSig;
			inA.prevPeak.cleanPlane = &noisyPrev;
			inA.prevPeak.motion = &stillMv;
			inA.nextPeak.cleanPlane = &cleanNext;
			inA.nextPeak.motion = &stillMv;

			TdV2ReferenceEngine cpuA(cfg);
			const FrameProcessResult resCpuA = cpuA.ProcessFrame(inA);
			LumaGpuGuard gpuA(wctx.gpu, cfg);
			ag.arena.BeginFrame();
			const GpuProcessResult resGpuA = gpuA.eng.ProcessFrame(wctx.gpu, wctx.dispatch, inA, &ag.arena);
			Assert::IsTrue(!resGpuA.outputY.Empty() && !resGpuA.scratchShort, L"Part (a): GPU ProcessFrame must succeed");

			Assert::IsTrue(resCpuA.empiricalOwnError.valid, L"Part (a): CPU A2e prior must be valid");

			// Measure true M-band C_00 (noisyPrev), C_11 (cleanNext), C_01 on the exact same inA frame:
			// Rule 3 same-input negative control: naive k=0 selection (before min-C_kk tie-break) violates <= 1.25 * c11MeanM!
			const ThreeBandPlanes curB = DecomposeActiveBands(cleanSig, ActiveRect::Full(w, h), nullptr);
			const ThreeBandPlanes prvB = DecomposeActiveBands(noisyPrev, ActiveRect::Full(w, h), nullptr);
			const ThreeBandPlanes nxtB = DecomposeActiveBands(cleanNext, ActiveRect::Full(w, h), nullptr);
			double c00MeanM = 0.0, c11MeanM = 0.0, c01MeanM = 0.0, eCurMeanM = 0.0, ePrvMeanM = 0.0;
			for (size_t i = 0; i < curB.M.v.size(); ++i)
			{
				const double d0 = curB.M.v[i] - prvB.M.v[i];
				const double d1 = curB.M.v[i] - nxtB.M.v[i];
				c00MeanM += d0 * d0;
				c11MeanM += d1 * d1;
				c01MeanM += d0 * d1;
				eCurMeanM += curB.M.v[i] * curB.M.v[i];
				ePrvMeanM += prvB.M.v[i] * prvB.M.v[i];
			}
			const double invN = 1.0 / static_cast<double>(curB.M.v.size());
			c00MeanM *= invN; c11MeanM *= invN; c01MeanM *= invN; eCurMeanM *= invN; ePrvMeanM *= invN;
			const double bandTransferM = ComputeBandWhiteNoiseGains().mid;
			const double nEffMUnpooled = EffectiveSamplesForBand(1, 256.0);
			const double naiveSe0 = SamplingVarianceOfCrossMoment(c00MeanM, c11MeanM, c01MeanM, nEffMUnpooled);
			const double naiveSe1 = SamplingVarianceOfCrossMoment(c11MeanM, c00MeanM, c01MeanM, nEffMUnpooled);
			Assert::AreEqual(naiveSe0, naiveSe1, 1e-12, L"Part (a) negative control: K=2 SamplingVarianceOfCrossMoment is symmetric");
			const double naiveK0DeltaE = (std::max)(0.0,
				EstimateEnergyDeficitC(ePrvMeanM, eCurMeanM, 0.0, bandTransferM, 1.0) -
				ComputeNonSharperExcessRefNoise(eCurMeanM, ePrvMeanM, c00MeanM, 0.0, 1.0, nEffMUnpooled, 0.0));
			const double naiveK0Est = (std::min)(c00MeanM, naiveK0DeltaE);
			Assert::IsTrue(naiveK0Est > 1.25 * c11MeanM,
				WMsg("Part (a) negative control: naive k=0 unpooled estimate must violate <= 1.25*c11 (naive=%.4f vs c11=%.4f)",
					naiveK0Est, c11MeanM).c_str());

			const double uM = resCpuA.empiricalOwnError.ForBandClass(1, 1);
			Assert::IsTrue(uM <= 1.25 * c11MeanM,
				WMsg("Part (a): K=2 min-C_kk tie-break must pick clean nextPeak (uM=%.4f vs c11=%.4f)", uM, c11MeanM).c_str());
			const double diffA = maxAbsDiff(resCpuA.outputY, resGpuA.outputY);
			Assert::IsTrue(diffA <= 1e-3,
				WMsg("Part (a): CPU/GPU output parity must stay <= 1e-3 (got %.6f)", diffA).c_str());

			// Negative control (blurry nextPeak has smaller C_11 than sharp prevPeak):
			// !blurrierRef tier MUST win over min-C_kk so sharp prevPeak is NOT suppressed by blurry nextPeak!
			const TdV2Plane sharpPrev = makeMidTexture(50.0);
			const TdV2Plane midCur = makeMidTexture(30.0);    // |cur - prev| = 20
			const TdV2Plane blurryNext = makeMidTexture(15.0); // |cur - next| = 15 < 20, but spatially blurrier!
			FrameProcessInput inBlur{};
			inBlur.seq = 1;
			inBlur.receivedY = midCur;
			inBlur.hasCleanSplit = true;
			inBlur.cleanY = midCur;
			inBlur.prevPeak.cleanPlane = &sharpPrev;
			inBlur.prevPeak.motion = &stillMv;
			inBlur.nextPeak.cleanPlane = &blurryNext;
			inBlur.nextPeak.motion = &stillMv;

			TdV2ReferenceEngine cpuBlur(cfg);
			const FrameProcessResult resCpuBlur = cpuBlur.ProcessFrame(inBlur);
			LumaGpuGuard gpuBlur(wctx.gpu, cfg);
			ag.arena.BeginFrame();
			const GpuProcessResult resGpuBlur = gpuBlur.eng.ProcessFrame(wctx.gpu, wctx.dispatch, inBlur, &ag.arena);
			Assert::IsTrue(!resGpuBlur.outputY.Empty() && !resGpuBlur.scratchShort, L"Blurry-ref control: GPU ProcessFrame must succeed");
			Assert::IsTrue(resCpuBlur.empiricalOwnError.valid, L"Blurry-ref control: A2e must be valid");
			Assert::IsTrue(resCpuBlur.empiricalOwnError.ForBandClass(1, 1) > 1.0,
				WMsg("Blurry-ref control: sharp prevPeak must win over blurry nextPeak (uM=%.4f)",
					resCpuBlur.empiricalOwnError.ForBandClass(1, 1)).c_str());
			const double diffBlur = maxAbsDiff(resCpuBlur.outputY, resGpuBlur.outputY);
			Assert::IsTrue(diffBlur <= 1e-3,
				WMsg("Blurry-ref control: CPU/GPU parity must stay <= 1e-3 (got %.6f)", diffBlur).c_str());
		}

		// -----------------------------------------------------------------
		// Part (b): K=1 SNR=15 dB textured cell pooled cHilbert + blurred-valley positive control
		// -----------------------------------------------------------------
		{
			Config cfg = MakePreset(Preset::RealTime, Mode::On);
			cfg.sourceBits = 10;
			cfg.realTimeLmOnly = false;
			cfg.enableA2eEmpiricalPrior = true;
			cfg.enableEmpiricalBayesShrinkage = true;
			cfg.enableAsymmetricBlindC = false;

			ArenaGuard ag(wctx.gpu);
			Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(wctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));

			const TdV2Plane cleanSig = makeMidTexture(40.0);
			const TdV2Plane heavyBlurCur = makeMidTexture(12.0);
			TdV2Plane warmPrev = cleanSig;
			TdV2Plane warmNext = cleanSig;
			std::mt19937 rngB(20261215u);
			std::normal_distribution<double> warmNoise(0.0, 0.5);
			for (size_t i = 0; i < cleanSig.v.size(); ++i)
			{
				warmPrev.v[i] += warmNoise(rngB);
				warmNext.v[i] += warmNoise(rngB);
			}

			// Measure M-band signal energy E_S and build exact SNR=15 dB noisy prevPeak (V_1 = E_S / 10^1.5).
			const ThreeBandPlanes sigB = DecomposeActiveBands(cleanSig, ActiveRect::Full(w, h), nullptr);
			double eSigM = 0.0;
			for (double v : sigB.M.v) eSigM += v * v;
			eSigM /= static_cast<double>(sigB.M.v.size());
			const BandWhiteNoiseGains gains = ComputeBandWhiteNoiseGains();
			const double targetVarM = eSigM / std::pow(10.0, 1.5); // 15 dB SNR in Band M
			const double noiseSigmaFull = std::sqrt(targetVarM / gains.mid);
			std::normal_distribution<double> snr15Noise(0.0, noiseSigmaFull);
			TdV2Plane noisyPrev15(w, h, 0.0);
			for (size_t i = 0; i < cleanSig.v.size(); ++i)
				noisyPrev15.v[i] = cleanSig.v[i] + snr15Noise(rngB);

			// Warm up A2e history with 1 damaged K=2 valley frame (high held U_prior_M >> targetVarM).
			FrameProcessInput inWarm{};
			inWarm.seq = 1;
			inWarm.frameRole = QualityPattern::FrameRole::NonReference;
			inWarm.receivedY = heavyBlurCur;
			inWarm.hasCleanSplit = true;
			inWarm.cleanY = heavyBlurCur;
			inWarm.prevPeak.cleanPlane = &warmPrev;
			inWarm.prevPeak.motion = &stillMv;
			inWarm.nextPeak.cleanPlane = &warmNext;
			inWarm.nextPeak.motion = &stillMv;

			// Frame 2 (K=1): clean current frame + SNR=15 dB noisy prevPeak.
			FrameProcessInput inK1{};
			inK1.seq = 2;
			inK1.frameRole = QualityPattern::FrameRole::NonReference;
			inK1.receivedY = cleanSig;
			inK1.hasCleanSplit = true;
			inK1.cleanY = cleanSig;
			inK1.prevPeak.cleanPlane = &noisyPrev15;
			inK1.prevPeak.motion = &stillMv;

			TdV2ReferenceEngine cpuB(cfg);
			(void)cpuB.ProcessFrame(inWarm);
			const FrameProcessResult resCpuB = cpuB.ProcessFrame(inK1);

			LumaGpuGuard gpuB(wctx.gpu, cfg);
			ag.arena.BeginFrame();
			(void)gpuB.eng.ProcessFrame(wctx.gpu, wctx.dispatch, inWarm, &ag.arena);
			ag.arena.BeginFrame();
			const GpuProcessResult resGpuB = gpuB.eng.ProcessFrame(wctx.gpu, wctx.dispatch, inK1, &ag.arena);
			Assert::IsTrue(!resGpuB.outputY.Empty() && !resGpuB.scratchShort, L"Part (b): GPU ProcessFrame must succeed");

			// Measure interior-cell M-band error transferred from noisyPrev15 into cleanSig.
			const ThreeBandPlanes outB = DecomposeActiveBands(resCpuB.outputY, ActiveRect::Full(w, h), nullptr);
			const ThreeBandPlanes refB = DecomposeActiveBands(noisyPrev15, ActiveRect::Full(w, h), nullptr);
			double outErrM = 0.0, refErrM = 0.0, intCurEM = 0.0, intRefEM = 0.0;
			size_t intCnt = 0;
			for (int y = kCanonicalBlockPx; y < h - kCanonicalBlockPx; ++y)
			{
				for (int x = kCanonicalBlockPx; x < w - kCanonicalBlockPx; ++x)
				{
					const double cs = sigB.M.at(x, y);
					const double rs = refB.M.at(x, y);
					const double eo = outB.M.at(x, y) - cs;
					const double er = rs - cs;
					outErrM += eo * eo;
					refErrM += er * er;
					intCurEM += cs * cs;
					intRefEM += rs * rs;
					++intCnt;
				}
			}
			// Rule 3 same-input negative control: pre-fix unpooled 1x1 nEffOwn (~40.74) on inK1's exact interior cells
			// leaves cHilbOwn / c00 high enough that naive transfer ratio (cHilbOwn / c00)^2 violates <= 0.55 (> 0.75)!
			const double invInt = 1.0 / static_cast<double>(intCnt);
			const double intC00M = refErrM * invInt;
			const double qFloorM10 = (DepthScale(10) * DepthScale(10) / 12.0) * gains.mid;
			const double nEffOwnM = EffectiveSamplesForBand(1, 256.0);
			const double naiveCHilbOwn = ComputeHilbertInnerProductCap(
				intCurEM * invInt, intRefEM * invInt, intC00M, intC00M, 0.0, 1.0, nEffOwnM, qFloorM10);
			const double naiveTransferRatio = (naiveCHilbOwn / (std::max)(1e-12, intC00M)) *
				(naiveCHilbOwn / (std::max)(1e-12, intC00M));
			Assert::IsTrue(naiveTransferRatio > 0.75,
				WMsg("Part (b) negative control: unpooled 1x1 nEffOwn must violate <= 0.55 cap on inK1 (naive=%.4f)",
					naiveTransferRatio).c_str());

			const double noiseTransferRatio = outErrM / (std::max)(1e-12, refErrM);
			// Post-fix 3x3 pooled nEffPool (~366.7) tightens 2*sePol by 3x -> noiseTransferRatio <= 0.55!
			Assert::IsTrue(noiseTransferRatio <= 0.55,
				WMsg("Part (b): pooled K=1 cHilbert must throttle SNR=15 dB noise transfer <= 0.55 (got %.4f)", noiseTransferRatio).c_str());
			const double diffB = maxAbsDiff(resCpuB.outputY, resGpuB.outputY);
			Assert::IsTrue(diffB <= 1e-3,
				WMsg("Part (b): CPU/GPU parity on K=1 SNR=15 dB must stay <= 1e-3 (got %.6f)", diffB).c_str());

			// Positive control: blurred valley (cur = 0.5*S, clean prevPeak = S) on K=1 must STILL recover >= +2.0 dB!
			const TdV2Plane valleyCur = makeMidTexture(20.0);
			FrameProcessInput inVal{};
			inVal.seq = 2;
			inVal.frameRole = QualityPattern::FrameRole::NonReference;
			inVal.receivedY = valleyCur;
			inVal.hasCleanSplit = true;
			inVal.cleanY = valleyCur;
			inVal.prevPeak.cleanPlane = &warmPrev;
			inVal.prevPeak.motion = &stillMv;

			TdV2ReferenceEngine cpuVal(cfg);
			(void)cpuVal.ProcessFrame(inWarm);
			const FrameProcessResult resCpuVal = cpuVal.ProcessFrame(inVal);

			LumaGpuGuard gpuVal(wctx.gpu, cfg);
			ag.arena.BeginFrame();
			(void)gpuVal.eng.ProcessFrame(wctx.gpu, wctx.dispatch, inWarm, &ag.arena);
			ag.arena.BeginFrame();
			const GpuProcessResult resGpuVal = gpuVal.eng.ProcessFrame(wctx.gpu, wctx.dispatch, inVal, &ag.arena);
			Assert::IsTrue(!resGpuVal.outputY.Empty() && !resGpuVal.scratchShort, L"Part (b) positive control: GPU ProcessFrame must succeed");

			double mseValIn = 0.0, mseValOut = 0.0;
			for (size_t i = 0; i < cleanSig.v.size(); ++i)
			{
				const double di = valleyCur.v[i] - cleanSig.v[i];
				const double do_ = resCpuVal.outputY.v[i] - cleanSig.v[i];
				mseValIn += di * di;
				mseValOut += do_ * do_;
			}
			double psnrValIn = 0.0, psnrValOut = 0.0;
			ComputePsnrDb(mseValIn / cleanSig.v.size(), 1023.0, psnrValIn);
			ComputePsnrDb(mseValOut / cleanSig.v.size(), 1023.0, psnrValOut);
			Assert::IsTrue(psnrValOut - psnrValIn >= 2.0,
				WMsg("Part (b) positive control: K=1 blurred valley must still recover >= +2.0 dB (got %+.3f dB)", psnrValOut - psnrValIn).c_str());
			const double diffVal = maxAbsDiff(resCpuVal.outputY, resGpuVal.outputY);
			Assert::IsTrue(diffVal <= 1e-3,
				WMsg("Part (b) positive control: CPU/GPU parity must stay <= 1e-3 (got %.6f)", diffVal).c_str());
		}
		wctx.AssertCleanLog("Phase2C_K2NoisyAnchorTieBreak_And_K1PooledHilbertCap_WithNegativeControls");
	}


	BEGIN_TEST_METHOD_ATTRIBUTE(Phase3_T4_MinPeakDisocclusionVoter_EndToEndCpuAndGpuParity)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Phase3_T4_MinPeakDisocclusionVoter_EndToEndCpuAndGpuParity)
	{
		using namespace TdV2;
		using namespace TdV2::Gpu;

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

		struct LumaGuard
		{
			pl_gpu gpu = nullptr;
			TdV2GpuEngine eng;
			LumaGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
			~LumaGuard() { eng.Release(gpu); }
		};

		struct TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			explicit TexGuard(pl_gpu g) : gpu(g) {}
			~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		};

		CheckedWarpCtx ctx;
		ctx.AssertReady();

		const int w = 64, h = 64;
		const int cw = 4, ch = 4;
		const ActiveRect full = ActiveRect::Full(w, h);
		const CellMotionField stillMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const int cellPx = 16;
		constexpr double kPiVal = 3.14159265358979323846;
		auto makeDisoccScene = [&](double waveAmp, double mhScale, double fgCheckerAmp) -> TdV2Plane {
			TdV2Plane p(w, h, 480.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double sharedM = 480.0 + mhScale * 28.0 * std::sin(0.60 * x + 0.55 * y);
					const double waveL = waveAmp * std::sin(2.0 * kPiVal * (static_cast<double>(x % cellPx) + 0.5) / static_cast<double>(cellPx));
					const bool inCell11 = (x >= 16 && x < 32 && y >= 16 && y < 32);
					const double checkerH = inCell11 ? ((((x + y) & 1) == 0 ? 1.0 : -1.0) * fgCheckerAmp) : 0.0;
					p.at(x, y) = sharedM + (inCell11 ? waveL : 0.0) + checkerH;
				}
			}
			return p;
		};

		const TdV2Plane fg720 = makeDisoccScene(65.0, 1.0, 95.0);
		const TdV2Plane occPrev710 = makeDisoccScene(60.0, 1.0, 18.0);
		const TdV2Plane bg320 = makeDisoccScene(0.0, 1.0, 20.0);
		const TdV2Plane curBg = makeDisoccScene(0.0, 0.85, 20.0);

		auto cell11MeanErr = [](const TdV2Plane& out, const TdV2Plane& target) -> double {
			double s = 0.0;
			int cnt = 0;
			for (int y = 18; y < 30; ++y)
				for (int x = 18; x < 30; ++x)
				{
					s += std::fabs(out.at(x, y) - target.at(x, y));
					++cnt;
				}
			return cnt > 0 ? s / cnt : 0.0;
		};

		auto maxAbsDiff = [](const TdV2Plane& a, const TdV2Plane& b) -> double {
			double m = 0.0;
			for (size_t i = 0; i < a.v.size(); ++i)
				m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
			return m;
		};

		auto runSequence = [&](bool enableVoter, FrameProcessResult& outCpu, GpuProcessResult& outGpu,
			GpuFrameOutput& outRawGo, StandInRegistry& outRawSi) {
			Config cfg = MakePreset(Preset::RealTime, Mode::On);
			cfg.enableNorm16RealTimeBands = false;
			cfg.enableBandRingCache = false;
			cfg.enableCarryForward = false;
			cfg.enableAnchoredCarry = true;
			cfg.enableDpbDetailBankV2 = true;
			cfg.enableDpbAgreementVoter = enableVoter;
			cfg.enableDpbNeighborhoodEnvelopeClamp = false;
			cfg.enablePerCornerHuber = false;
			cfg.enableEvidenceMotionGate = false;
			cfg.enableFocusMapBokehGate = false;
			cfg.enableA2eEmpiricalPrior = true;
			cfg.enableEmpiricalBayesShrinkage = false;
			cfg.enableAsymmetricBlindC = true;
			cfg.pixelBoundKappa = 3.0;

			VpSkeleton::PlTexBackend backend(ctx.gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));

			// seq = 1: Confirmed Peak seeding DPB anchor (fg720 in cell (1,1))
			FrameProcessInput in0{};
			in0.seq = 1;
			in0.isConfirmedPeak = true;
			in0.frameRole = QualityPattern::FrameRole::Peak;
			in0.receivedY = fg720;
			in0.hasCleanSplit = true;
			in0.cleanY = fg720;
			in0.hasStepPrior = true;
			in0.estimatedStepDelta = 56.0;

			// seq = 2: Intermediate carry hop advancing anchorAge to 1 -> 2
			FrameProcessInput in1{};
			in1.seq = 2;
			in1.isConfirmedPeak = false;
			in1.frameRole = QualityPattern::FrameRole::NonReference;
			in1.receivedY = fg720;
			in1.hasCleanSplit = true;
			in1.cleanY = fg720;
			in1.prevPeak = { &fg720, &stillMv, false };
			in1.hasCarryMotion = true;
			in1.carryMotion = stillMv;
			in1.hasAnchorComposedMotion = true;
			in1.anchorComposedMotion = stillMv;
			in1.hasStepPrior = true;
			in1.estimatedStepDelta = 56.0;

			// seq = 3 (anchorAge == 2): Disoccluded cell (1,1) = curBg, occluded prevPeak = occPrev710, matching nextPeak = bg320, stale DPB anchor = fg720
			FrameProcessInput in2{};
			in2.seq = 3;
			in2.isConfirmedPeak = false;
			in2.frameRole = QualityPattern::FrameRole::NonReference;
			in2.receivedY = curBg;
			in2.hasCleanSplit = true;
			in2.cleanY = curBg;
			in2.prevPeak = { &occPrev710, &stillMv, false };
			in2.nextPeak = { &bg320, &stillMv, false };
			in2.hasCarryMotion = true;
			in2.carryMotion = stillMv;
			in2.hasAnchorComposedMotion = true;
			in2.anchorComposedMotion = stillMv;
			in2.hasStepPrior = true;
			in2.estimatedStepDelta = 56.0;

			TdV2ReferenceEngine cpuEng(cfg);
			(void)cpuEng.ProcessFrame(in0);
			(void)cpuEng.ProcessFrame(in1);
			outCpu = cpuEng.ProcessFrame(in2);

			LumaGuard gpuEng(ctx.gpu, cfg);
			arena.BeginFrame();
			(void)gpuEng.eng.ProcessFrame(ctx.gpu, ctx.dispatch, in0, &arena);
			arena.BeginFrame();
			(void)gpuEng.eng.ProcessFrame(ctx.gpu, ctx.dispatch, in1, &arena);
			arena.BeginFrame();
			outGpu = gpuEng.eng.ProcessFrame(ctx.gpu, ctx.dispatch, in2, &arena);
			Assert::IsTrue(!outGpu.outputY.Empty() && !outGpu.scratchShort, L"ProcessFrame GPU must succeed");

			// Also verify PROD-23 counter summary on live ProcessFrameGpu with readbackCellDiagnostics = false!
			LumaGuard gpuRaw(ctx.gpu, cfg);
			auto uploadR32 = [&](const TdV2Plane& pl, TexGuard& tg) {
				std::vector<float> buf(pl.v.size());
				for (size_t i = 0; i < pl.v.size(); ++i) buf[i] = static_cast<float>(pl.v[i]);
				pl_tex_params tp{};
				tp.w = w; tp.h = h;
				tp.format = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
				tp.sampleable = true; tp.storable = true; tp.host_writable = true; tp.host_readable = true;
				tg.tex = pl_tex_create(ctx.gpu, &tp);
				Assert::IsNotNull(tg.tex);
				pl_tex_transfer_params xp{};
				xp.tex = tg.tex; xp.ptr = buf.data(); xp.row_pitch = static_cast<size_t>(w) * sizeof(float);
				Assert::IsTrue(pl_tex_upload(ctx.gpu, &xp));
			};
			TexGuard tFg(ctx.gpu), tOcc(ctx.gpu), tBg(ctx.gpu), tCurBg(ctx.gpu), tOut(ctx.gpu);
			uploadR32(fg720, tFg);
			uploadR32(occPrev710, tOcc);
			uploadR32(bg320, tBg);
			uploadR32(curBg, tCurBg);
			{
				pl_tex_params tp{};
				tp.w = w; tp.h = h;
				tp.format = VpSkeleton::PlTexBackend::FindFormat(ctx.gpu, VpSkeleton::TexFormat::R32F);
				tp.sampleable = true; tp.storable = true; tp.host_readable = true;
				tOut.tex = pl_tex_create(ctx.gpu, &tp);
				Assert::IsNotNull(tOut.tex);
			}
			GpuFrameInput g0{};
			g0.seq = 1; g0.w = w; g0.h = h; g0.activeRect = full;
			g0.isConfirmedPeak = true; g0.frameRole = QualityPattern::FrameRole::Peak;
			g0.receivedYTex = tFg.tex; g0.cleanYTex = tFg.tex; g0.hasCleanSplit = true;
			g0.hasStepPrior = true; g0.estimatedStepDelta = 56.0;
			GpuFrameOutput go0{}; go0.outputYTex = tOut.tex; go0.readbackCellDiagnostics = false;
			arena.BeginFrame();
			Assert::IsTrue(gpuRaw.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, g0, go0, &arena) && go0.succeeded);

			GpuFrameInput g1 = g0;
			g1.seq = 2; g1.isConfirmedPeak = false; g1.frameRole = QualityPattern::FrameRole::NonReference;
			g1.prevPeak.cleanTex = tFg.tex; g1.prevPeak.motion = &stillMv;
			g1.hasCarryMotion = true; g1.carryMotion = stillMv;
			g1.hasAnchorComposedMotion = true; g1.anchorComposedMotion = stillMv;
			GpuFrameOutput go1{}; go1.outputYTex = tOut.tex; go1.readbackCellDiagnostics = false;
			arena.BeginFrame();
			Assert::IsTrue(gpuRaw.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, g1, go1, &arena) && go1.succeeded);

			GpuFrameInput g2 = g1;
			g2.seq = 3;
			g2.receivedYTex = tCurBg.tex; g2.cleanYTex = tCurBg.tex;
			g2.prevPeak.cleanTex = tOcc.tex; g2.prevPeak.motion = &stillMv;
			g2.nextPeak.cleanTex = tBg.tex; g2.nextPeak.motion = &stillMv;
			outRawGo = {};
			outRawGo.outputYTex = tOut.tex;
			outRawGo.readbackCellDiagnostics = false;
			outRawSi = {};
			arena.BeginFrame();
			Assert::IsTrue(gpuRaw.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, g2, outRawGo, &arena, &outRawSi) && outRawGo.succeeded);
		};

		FrameProcessResult cpuOn{}, cpuOff{};
		GpuProcessResult gpuOn{}, gpuOff{};
		GpuFrameOutput rawGoOn{}, rawGoOff{};
		StandInRegistry rawSiOn{}, rawSiOff{};

		runSequence(true, cpuOn, gpuOn, rawGoOn, rawSiOn);
		runSequence(false, cpuOff, gpuOff, rawGoOff, rawSiOff);

		Assert::IsTrue(cpuOn.voterCarryVetoCells >= 1u, L"T4 voter enabled: CPU must veto >= 1 disoccluded stale-carry cell");
		Assert::IsTrue(gpuOn.voterCarryVetoCells >= 1u, L"T4 voter enabled: GPU must veto >= 1 disoccluded stale-carry cell");
		Assert::IsTrue(rawGoOn.voterCarryVetoCells >= 1u && rawSiOn.IsActive(StandInKind::VoterCarryVetoed),
			L"PROD-23: RealTime GPU counter summary (readbackCellDiagnostics=false) must report voterCarryVetoCells >= 1 and StandInKind::VoterCarryVetoed");
		Assert::IsTrue(maxAbsDiff(cpuOn.outputY, gpuOn.outputY) <= 1e-3,
			L"T4 voter enabled: CPU==GPU parity must stay <= 1e-3");
		Assert::IsTrue(cell11MeanErr(cpuOn.outputY, bg320) < 4.0 && cell11MeanErr(gpuOn.outputY, bg320) < 4.0,
			L"T4 voter enabled: disoccluded cell (1,1) mean error must stay < 4.0 codes");

		// Rule-3 negative control: enableDpbAgreementVoter = false lets stale carry contaminate cell (1,1) by > 15.0 codes.
		Assert::AreEqual(size_t(0u), cpuOff.voterCarryVetoCells, L"Negative control: voter OFF must report 0 vetoed cells on CPU");
		Assert::AreEqual(size_t(0u), rawGoOff.voterCarryVetoCells, L"Negative control: voter OFF must report 0 vetoed cells on GPU");
		Assert::IsFalse(rawSiOff.IsActive(StandInKind::VoterCarryVetoed), L"Negative control: voter OFF must not engage VoterCarryVetoed");
		Assert::IsTrue(cell11MeanErr(cpuOff.outputY, bg320) > 15.0 && cell11MeanErr(gpuOff.outputY, bg320) > 15.0,
			L"Negative control: voter OFF must allow stale DPB anchor carry to contaminate disoccluded cell (1,1) by > 15.0 codes");

		ctx.AssertCleanLog();
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(Phase3_GopEpochNegativeControl_And_RealTimeLmOnlyGpuParity)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Phase3_GopEpochNegativeControl_And_RealTimeLmOnlyGpuParity)
	{
		using namespace TdV2;
		using namespace TdV2::Gpu;

		// 1. GOP-epoch same-input negative control: without FrameRole::Peak, 6 x hiPrior (1.00) outvotes 2 x loPrior (0.12).
		{
			EmpiricalOwnErrorPrior hiPrior, loPrior, emptyPrior;
			hiPrior.valid = true;
			loPrior.valid = true;
			for (int b = 0; b < 3; ++b)
			{
				for (int ac = 0; ac < kA2eActivityClasses; ++ac)
				{
					hiPrior.U[b][ac] = 1.00;
					hiPrior.cellCount[b][ac] = 32;
					loPrior.U[b][ac] = 0.12;
					loPrior.cellCount[b][ac] = 32;
				}
			}

			A2ePriorHistory histNoPeak, histWithPeak;
			for (int i = 0; i < 6; ++i)
			{
				histNoPeak.ApplyCapAndRecord(hiPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
				histWithPeak.ApplyCapAndRecord(hiPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
			}
			histWithPeak.ApplyCapAndRecord(emptyPrior, QualityPattern::FrameRole::Peak, 60.0, false, false);
			for (int i = 0; i < 2; ++i)
			{
				histNoPeak.ApplyCapAndRecord(loPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
				histWithPeak.ApplyCapAndRecord(loPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
			}
			const EmpiricalOwnErrorPrior heldNoPeak = histNoPeak.ApplyCapAndRecord(emptyPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
			const EmpiricalOwnErrorPrior heldWithPeak = histWithPeak.ApplyCapAndRecord(emptyPrior, QualityPattern::FrameRole::NonReference, 60.0, false, false);
			Assert::IsTrue(heldNoPeak.valid && heldNoPeak.heldFromHistory);
			Assert::IsTrue(heldNoPeak.ForBandClass(1, 1) >= 0.95,
				L"No-Peak negative control: 6 hiPrior entries must keep rolling median >= 0.95");
			Assert::IsTrue(heldWithPeak.ForBandClass(1, 1) <= 0.20,
				L"Confirmed Peak GOP-epoch reset must lower rolling median to <= 0.20");
		}

		// 2. RealTime realTimeLmOnly CPU==GPU WARP parity + Nyquist (pi, pi) checkerboard grain-passthrough control.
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

		struct LumaGuard
		{
			pl_gpu gpu = nullptr;
			TdV2GpuEngine eng;
			LumaGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
			~LumaGuard() { eng.Release(gpu); }
		};

		CheckedWarpCtx ctx;
		ctx.AssertReady();

		const int w = 64, h = 64;
		TdV2Plane cleanPeak(w, h), pk1(w, h), pk2(w, h), blurredCur(w, h), recCurWithChecker(w, h);
		std::mt19937 rngLm(4242u);
		std::normal_distribution<double> pkNoise(0.0, 0.35);
		const double checkerAmp = 10.0;
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double m = 512.0 + 52.0 * std::sin(0.45 * x) * std::cos(0.40 * y);
				const double checker = (((x + y) & 1) == 0) ? checkerAmp : -checkerAmp;
				const double orthoChecker = ((x & 1) == 0) ? (1.2 * checkerAmp) : (-1.2 * checkerAmp);
				cleanPeak.at(x, y) = m;
				pk1.at(x, y) = m + orthoChecker + pkNoise(rngLm);
				pk2.at(x, y) = m + orthoChecker + pkNoise(rngLm);
				blurredCur.at(x, y) = 512.0 + 16.0 * std::sin(0.45 * x) * std::cos(0.40 * y);
				recCurWithChecker.at(x, y) = blurredCur.at(x, y) + checker;
			}
		}

		const CellMotionField stillMv = CellMotionField::Uniform(4, 4, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		Config rtCfg = MakePreset(Preset::RealTime, Mode::On);
		rtCfg.enableNorm16RealTimeBands = false;
		rtCfg.realTimeLmOnly = true;
		rtCfg.pixelBoundKappa = 2.0;

		FrameProcessInput in{};
		in.seq = 1;
		in.receivedY = recCurWithChecker;
		in.hasCleanSplit = true;
		in.cleanY = blurredCur;
		in.prevPeak.cleanPlane = &pk1;
		in.prevPeak.motion = &stillMv;
		in.nextPeak.cleanPlane = &pk2;
		in.nextPeak.motion = &stillMv;

		VpSkeleton::PlTexBackend backend(ctx.gpu);
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
		Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, rtCfg), VpSkeleton::Tier::T2)));

		const FrameProcessResult cpuRes = TdV2ReferenceEngine(rtCfg).ProcessFrame(in);
		LumaGuard gpuEng(ctx.gpu, rtCfg);
		arena.BeginFrame();
		const GpuProcessResult gpuRes = gpuEng.eng.ProcessFrame(ctx.gpu, ctx.dispatch, in, &arena);
		Assert::IsTrue(!gpuRes.outputY.Empty() && !gpuRes.scratchShort, L"realTimeLmOnly GPU ProcessFrame must succeed");
		Assert::IsTrue(cpuRes.realTimeLmOnlyActive && gpuRes.realTimeLmOnlyActive,
			L"realTimeLmOnlyActive must be true on both CPU and GPU");

		double maxDiff = 0.0;
		double mseIn = 0.0, mseOut = 0.0;
		double checkerDotIn = 0.0, checkerDotLm = 0.0;
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double checker = (((x + y) & 1) == 0) ? checkerAmp : -checkerAmp;
				const double targetWithChecker = cleanPeak.at(x, y) + checker;
				maxDiff = (std::max)(maxDiff, std::fabs(cpuRes.outputY.at(x, y) - gpuRes.outputY.at(x, y)));
				const double d0 = recCurWithChecker.at(x, y) - targetWithChecker;
				const double d1 = gpuRes.outputY.at(x, y) - targetWithChecker;
				mseIn += d0 * d0;
				mseOut += d1 * d1;
				const double sign = (((x + y) & 1) == 0) ? 1.0 : -1.0;
				checkerDotIn += recCurWithChecker.at(x, y) * sign;
				checkerDotLm += gpuRes.outputY.at(x, y) * sign;
			}
		}
		Assert::IsTrue(maxDiff <= 1e-3, L"realTimeLmOnly CPU==GPU parity must stay <= 1e-3");
		double psnrIn = 0.0, psnrOut = 0.0;
		ComputePsnrDb(mseIn / cleanPeak.v.size(), 1023.0, psnrIn);
		ComputePsnrDb(mseOut / cleanPeak.v.size(), 1023.0, psnrOut);
		Assert::IsTrue(psnrOut - psnrIn >= 1.2, L"realTimeLmOnly GPU PSNR restoration must remain >= +1.2 dB");

		const double lmRetention = checkerDotLm / (std::max)(1e-9, checkerDotIn);
		Assert::IsTrue(std::fabs(lmRetention - 1.0) <= 1e-3,
			L"realTimeLmOnly must preserve ~100% of Nyquist (pi, pi) checkerboard own grain");

		// Rule-3 negative control: unguarded realTimeLmOnly = false with leaked grain in cleanY and retainedGrainVar = 0 wipes > 40% of Nyquist checkerboard.
		Config negCfg = rtCfg;
		negCfg.realTimeLmOnly = false;
		FrameProcessInput negIn = in;
		negIn.hasCleanSplit = true;
		negIn.cleanY = recCurWithChecker;
		negIn.retainedGrainVar.assign(16u, 0.0);
		const FrameProcessResult negRes = TdV2ReferenceEngine(negCfg).ProcessFrame(negIn);
		double checkerDotNeg = 0.0;
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				checkerDotNeg += negRes.outputY.at(x, y) * ((((x + y) & 1) == 0) ? 1.0 : -1.0);
		const double negRetention = checkerDotNeg / (std::max)(1e-9, checkerDotIn);
		Assert::IsTrue(negRetention < 0.60,
			L"Negative control: unguarded realTimeLmOnly=false with retainedGrainVar=0 must wipe >40% of Nyquist checkerboard");

		ctx.AssertCleanLog();
	}
};

} // namespace Tests
