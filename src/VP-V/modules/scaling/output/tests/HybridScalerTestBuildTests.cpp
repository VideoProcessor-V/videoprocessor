// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Track B Independent Red Team — Adversarial test suite for test-build-only hybrid scaler arms
// (AdaptiveDownscale::TestArm: FixedShrink, Kaiser8EnlargeHybrid, Kaiser8EnlargePure).
//
// Authoritative independent specs (NOT derived from HybridScalerTestArm.h):
//   - D:\codex\vp-handover\scaling-2026-12\HYBRID-SCALER-01-MARKS.md
//   - D:\codex\reviews-scratch\hybrid-scaler-03\s5.py & s3.py
//   - D:\codex\reviews-scratch\hybrid-scaler-02\lib.py, model.py, r5.py
//
// All expected reference values are computed by independent pure-C++14 implementations inside
// the anonymous namespace below. No HybridScalerTestArm.h helpers are used as ground truth.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/scaling/output/AdaptiveDownscale.h>
#include <VP-V/modules/scaling/shared/KernelTable.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <dxgi1_4.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;
		constexpr double kRefPqScale = 203.0 / 10000.0;
		constexpr double kRefPqM1 = 2610.0 / 16384.0;
		constexpr double kRefPqM2 = (2523.0 / 4096.0) * 128.0;
		constexpr double kRefPqC1 = 3424.0 / 4096.0;
		constexpr double kRefPqC2 = (2413.0 / 4096.0) * 32.0;
		constexpr double kRefPqC3 = (2392.0 / 4096.0) * 32.0;

		// -----------------------------------------------------------------
		// Independent pure-C++14 references from s5.py, s3.py, lib.py, model.py, r5.py
		// -----------------------------------------------------------------
		double RefSinc(double x)
		{
			const double ax = std::fabs(x);
			if (ax < 1e-12)
				return 1.0;
			return std::sin(kPi * ax) / (kPi * ax);
		}

		double RefBesselI0(double x)
		{
			const double ax = std::fabs(x);
			const double y = 0.25 * ax * ax;
			double s = 1.0;
			double term = 1.0;
			for (int k = 1; k <= 200; ++k)
			{
				const double kd = static_cast<double>(k);
				term *= y / (kd * kd);
				s += term;
				if (term <= 1e-16 * s)
					break;
			}
			return s;
		}

		double RefLanczos(double x, double radius)
		{
			const double ax = std::fabs(x);
			if (ax >= radius)
				return 0.0;
			return RefSinc(ax) * RefSinc(ax / radius);
		}

		double RefStretchedLanczos3(double x, double stretch)
		{
			return RefLanczos(x / stretch, 3.0);
		}

		double RefKaiserSinc(double x, double L, double cut, double beta)
		{
			const double ax = std::fabs(x);
			if (ax >= L)
				return 0.0;
			const double arg = 1.0 - (ax / L) * (ax / L);
			const double root = arg > 0.0 ? std::sqrt(arg) : 0.0;
			return RefSinc(ax * cut) * (RefBesselI0(beta * root) / RefBesselI0(beta));
		}

		double RefCatmullRom(double x)
		{
			const double ax = std::fabs(x);
			if (ax < 1.0)
				return 1.5 * ax * ax * ax - 2.5 * ax * ax + 1.0;
			if (ax < 2.0)
				return -0.5 * ax * ax * ax + 2.5 * ax * ax - 4.0 * ax + 2.0;
			return 0.0;
		}

		// IEC 61966-2-1 sRGB EOTF / OETF (model.py:78-81)
		double RefSrgbToLin(double v)
		{
			if (v <= 0.0)
				return 0.0;
			return v > 0.04045 ? std::pow((v + 0.055) / 1.055, 2.4) : v / 12.92;
		}

		double RefLinToSrgb(double v)
		{
			if (v <= 0.0)
				return 0.0;
			return v >= 0.0031308 ? 1.055 * std::pow(v, 1.0 / 2.4) - 0.055 : 12.92 * v;
		}

		// SMPTE ST 2084 PQ EOTF / OETF normalized to [0, 1] <-> [0, 10000 nits]
		double RefPqToLin(double v)
		{
			if (v <= 0.0)
				return 0.0;
			const double c = (std::min)(v, 1.0);
			const double e = std::pow(c, 1.0 / kRefPqM2);
			const double num = (std::max)(e - kRefPqC1, 0.0);
			const double den = (std::max)(kRefPqC2 - kRefPqC3 * e, 1e-12);
			return std::pow(num / den, 1.0 / kRefPqM1);
		}

		double RefLinToPq(double v)
		{
			if (v <= 0.0)
				return 0.0;
			const double c = (std::min)(v, 1.0);
			const double p = std::pow(c, kRefPqM1);
			return std::pow((kRefPqC1 + kRefPqC2 * p) / (1.0 + kRefPqC3 * p), kRefPqM2);
		}

		enum class RefKernelKind { Lanczos3Stretched, CatmullRom, KaiserSinc, Area };

		int ClampIdx(int idx, int n)
		{
			return idx < 0 ? 0 : (idx >= n ? n - 1 : idx);
		}

		// Exact model.py:19-40 separable resampling (Y pass then X pass) with replicate borders and ar clamp
		std::vector<double> RefOrtho1D(const std::vector<double>& src, int sw, int sh,
			bool alongX, int dstLen, RefKernelKind kind, double baseR, double stretch,
			double cut, double beta, double ar)
		{
			const int srcLen = alongX ? sw : sh;
			const int otherLen = alongX ? sh : sw;
			const int dw = alongX ? dstLen : sw;
			const int dh = alongX ? sh : dstLen;
			std::vector<double> dst(static_cast<size_t>(dw) * dh, 0.0);

			const double sc = static_cast<double>(srcLen) / static_cast<double>(dstLen);
			const double b = (std::max)(sc, 1.0);
			const double r = (kind == RefKernelKind::Lanczos3Stretched) ? (baseR * stretch) : baseR;
			const int taps = (kind == RefKernelKind::Area)
				? (static_cast<int>(std::ceil(sc)) + 2)
				: (static_cast<int>(std::ceil(r * b)) * 2);

			std::vector<double> w(static_cast<size_t>(taps), 0.0);
			for (int o = 0; o < dstLen; ++o)
			{
				if (kind == RefKernelKind::Area)
				{
					const double a = static_cast<double>(o) * sc;
					const double aEnd = a + sc;
					const int k0 = static_cast<int>(std::floor(a));
					const int k1 = static_cast<int>(std::floor(aEnd));
					std::vector<int> idxs;
					std::vector<double> ovs;
					double sum = 0.0;
					for (int k = k0; k <= k1; ++k)
					{
						const double ov = (std::max)(0.0, (std::min)(static_cast<double>(k + 1), aEnd) - (std::max)(static_cast<double>(k), a));
						if (ov > 0.0)
						{
							idxs.push_back(ClampIdx(k, srcLen));
							ovs.push_back(ov);
							sum += ov;
						}
					}
					const double inv = sum > 0.0 ? (1.0 / sum) : 0.0;
					for (int j = 0; j < otherLen; ++j)
					{
						double acc = 0.0;
						for (size_t t = 0; t < idxs.size(); ++t)
						{
							const int x = alongX ? idxs[t] : j;
							const int y = alongX ? j : idxs[t];
							acc += ovs[t] * inv * src[static_cast<size_t>(y) * sw + x];
						}
						const int ox = alongX ? o : j;
						const int oy = alongX ? j : o;
						dst[static_cast<size_t>(oy) * dw + ox] = acc;
					}
				}
				else
				{
					const double c = (static_cast<double>(o) + 0.5) * sc - 0.5;
					const int i0 = static_cast<int>(std::floor(c)) - (taps / 2) + 1;
					double wsum = 0.0;
					for (int t = 0; t < taps; ++t)
					{
						const double dx = (static_cast<double>(i0 + t) - c) / b;
						double val = 0.0;
						if (kind == RefKernelKind::Lanczos3Stretched)
							val = RefStretchedLanczos3(dx, stretch);
						else if (kind == RefKernelKind::CatmullRom)
							val = RefCatmullRom(dx);
						else if (kind == RefKernelKind::KaiserSinc)
							val = RefKaiserSinc(dx, baseR, cut, beta);
						w[static_cast<size_t>(t)] = val;
						wsum += val;
					}
					const double inv = std::fabs(wsum) > 1e-15 ? (1.0 / wsum) : 0.0;
					const int n0 = ClampIdx(static_cast<int>(std::floor(c)), srcLen);
					const int n1 = ClampIdx(static_cast<int>(std::floor(c)) + 1, srcLen);
					for (int j = 0; j < otherLen; ++j)
					{
						double acc = 0.0;
						for (int t = 0; t < taps; ++t)
						{
							const int k = ClampIdx(i0 + t, srcLen);
							const int x = alongX ? k : j;
							const int y = alongX ? j : k;
							acc += w[static_cast<size_t>(t)] * inv * src[static_cast<size_t>(y) * sw + x];
						}
						if (ar > 0.0 && dstLen > srcLen)
						{
							const double vp = src[static_cast<size_t>(alongX ? j : n0) * sw + (alongX ? n0 : j)];
							const double vq = src[static_cast<size_t>(alongX ? j : n1) * sw + (alongX ? n1 : j)];
							const double lo = (std::min)(vp, vq);
							const double hi = (std::max)(vp, vq);
							const double cl = (std::max)(lo, (std::min)(hi, acc));
							acc = acc + ar * (cl - acc);
						}
						const int ox = alongX ? o : j;
						const int oy = alongX ? j : o;
						dst[static_cast<size_t>(oy) * dw + ox] = acc;
					}
				}
			}
			return dst;
		}

		std::vector<double> RefOrtho2D(const std::vector<double>& src, int sw, int sh, int dw, int dh,
			RefKernelKind kind, double baseR, double stretch = 1.0, double cut = 1.0, double beta = 0.0, double ar = 0.0)
		{
			const std::vector<double> tmp = RefOrtho1D(src, sw, sh, false, dh, kind, baseR, stretch, cut, beta, ar);
			return RefOrtho1D(tmp, sw, dh, true, dw, kind, baseR, stretch, cut, beta, ar);
		}

		// Exact model.py:41-50 local range rng(p, h, w, rad)
		void RefLocalRange2D(const std::vector<double>& src, int sw, int sh, int dw, int dh, double rad,
			std::vector<double>& outLo, std::vector<double>& outHi)
		{
			std::vector<double> loY(static_cast<size_t>(sw) * dh, 0.0);
			std::vector<double> hiY(static_cast<size_t>(sw) * dh, 0.0);
			{
				const double sc = static_cast<double>(sh) / static_cast<double>(dh);
				const double b = (std::max)(sc, 1.0);
				const double r = (sh > dh) ? (rad * b / 1.5) : 1.0;
				for (int y = 0; y < dh; ++y)
				{
					const double c = (static_cast<double>(y) + 0.5) * sc - 0.5;
					int i0 = static_cast<int>(std::ceil(c - r + 1e-6));
					int i1 = static_cast<int>(std::floor(c + r - 1e-6));
					if (i1 < i0)
					{
						i0 = i1 = static_cast<int>(std::floor(c + 0.5));
					}
					for (int x = 0; x < sw; ++x)
					{
						double lo = std::numeric_limits<double>::infinity();
						double hi = -std::numeric_limits<double>::infinity();
						for (int k = i0; k <= i1; ++k)
						{
							const double v = src[static_cast<size_t>(ClampIdx(k, sh)) * sw + x];
							lo = (std::min)(lo, v);
							hi = (std::max)(hi, v);
						}
						loY[static_cast<size_t>(y) * sw + x] = lo;
						hiY[static_cast<size_t>(y) * sw + x] = hi;
					}
				}
			}
			outLo.assign(static_cast<size_t>(dw) * dh, 0.0);
			outHi.assign(static_cast<size_t>(dw) * dh, 0.0);
			{
				const double sc = static_cast<double>(sw) / static_cast<double>(dw);
				const double b = (std::max)(sc, 1.0);
				const double r = (sw > dw) ? (rad * b / 1.5) : 1.0;
				for (int y = 0; y < dh; ++y)
				{
					for (int x = 0; x < dw; ++x)
					{
						const double c = (static_cast<double>(x) + 0.5) * sc - 0.5;
						int i0 = static_cast<int>(std::ceil(c - r + 1e-6));
						int i1 = static_cast<int>(std::floor(c + r - 1e-6));
						if (i1 < i0)
						{
							i0 = i1 = static_cast<int>(std::floor(c + 0.5));
						}
						double lo = std::numeric_limits<double>::infinity();
						double hi = -std::numeric_limits<double>::infinity();
						for (int k = i0; k <= i1; ++k)
						{
							const int kc = ClampIdx(k, sw);
							lo = (std::min)(lo, loY[static_cast<size_t>(y) * sw + kc]);
							hi = (std::max)(hi, hiY[static_cast<size_t>(y) * sw + kc]);
						}
						outLo[static_cast<size_t>(y) * dw + x] = lo;
						outHi[static_cast<size_t>(y) * dw + x] = hi;
					}
				}
			}
		}

		// Exact model.py:82-83 separable [0.25, 0.5, 0.25] blur with replicate borders
		std::vector<double> RefBlurS3(const std::vector<double>& img, int w, int h)
		{
			const double k[3] = { 0.25, 0.5, 0.25 };
			std::vector<double> tmp(static_cast<size_t>(w) * h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					double acc = 0.0;
					for (int dx = -1; dx <= 1; ++dx)
						acc += k[dx + 1] * img[static_cast<size_t>(y) * w + ClampIdx(x + dx, w)];
					tmp[static_cast<size_t>(y) * w + x] = acc;
				}
			}
			std::vector<double> out(static_cast<size_t>(w) * h, 0.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					double acc = 0.0;
					for (int dy = -1; dy <= 1; ++dy)
						acc += k[dy + 1] * tmp[static_cast<size_t>(ClampIdx(y + dy, h)) * w + x];
					out[static_cast<size_t>(y) * w + x] = acc;
				}
			}
			return out;
		}

		// Exact s5.py:6 giveback(G, L, lo, hi, r) where G is already clipped to [lo, hi]
		std::vector<double> RefGiveback(const std::vector<double>& gClip, const std::vector<double>& lUnclipped,
			const std::vector<double>& lo, const std::vector<double>& hi, int w, int h, int r)
		{
			const size_t n = static_cast<size_t>(w) * h;
			std::vector<double> H(n, 0.0), diff(n, 0.0);
			for (size_t i = 0; i < n; ++i)
			{
				H[i] = (std::max)(gClip[i] - lo[i], 0.0);
				diff[i] = lUnclipped[i] - gClip[i];
			}
			std::vector<double> e = diff;
			std::vector<double> s = H;
			for (int pass = 0; pass < r; ++pass)
			{
				e = RefBlurS3(e, w, h);
				s = RefBlurS3(s, w, h);
			}
			std::vector<double> out(n, 0.0);
			for (size_t i = 0; i < n; ++i)
			{
				const double ratio = (std::max)(-0.5, (std::min)(3.0, e[i] / (std::max)(s[i], 1e-5)));
				out[i] = (std::max)(lo[i], (std::min)(hi[i], gClip[i] + H[i] * ratio));
			}
			return out;
		}

		// -----------------------------------------------------------------
		// Optional diagnostic PPM / CSV dump helper (env: VPV_SCALER_TEST_OUT_DIR)
		// -----------------------------------------------------------------
		std::string GetEnvString(const char* name)
		{
			char* v = nullptr;
			size_t n = 0;
			std::string out;
			if (_dupenv_s(&v, &n, name) == 0 && v)
				out = v;
			std::free(v);
			return out;
		}

		void WritePpmRgb(const std::string& path, const std::vector<float>& rgba, int w, int h,
			int x0, int y0, int cw, int ch, int zoom)
		{
			const int ow = cw * zoom;
			const int oh = ch * zoom;
			std::ofstream f(path, std::ios::binary | std::ios::trunc);
			if (!f)
				return;
			f.imbue(std::locale::classic());
			f << "P6\n" << ow << " " << oh << "\n255\n";
			for (int oy = 0; oy < oh; ++oy)
			{
				const int sy = ClampIdx(y0 + oy / zoom, h);
				for (int ox = 0; ox < ow; ++ox)
				{
					const int sx = ClampIdx(x0 + ox / zoom, w);
					const size_t idx = (static_cast<size_t>(sy) * w + sx) * 4;
					for (int c = 0; c < 3; ++c)
					{
						const float v = std::isfinite(rgba[idx + c]) ? rgba[idx + c] : 0.0f;
						const int byteVal = static_cast<int>(std::lround((std::max)(0.0f, (std::min)(1.0f, v)) * 255.0f));
						const unsigned char b = static_cast<unsigned char>(byteVal);
						f.write(reinterpret_cast<const char*>(&b), 1);
					}
				}
			}
		}

		void AppendMetricsCsv(const std::string& dir, const std::string& row)
		{
			if (dir.empty())
				return;
			const std::string path = dir + "\\hybrid_scaler_metrics.csv";
			bool needHeader = false;
			{
				std::ifstream check(path);
				needHeader = !check.good();
			}
			std::ofstream f(path, std::ios::app);
			if (!f)
				return;
			f.imbue(std::locale::classic());
			if (needHeader)
				f << "case,arm,domain,median_ms,p95_ms,vram_delta_mb,est_tex_bytes,max_abs_err_codes,dark_undershoot_codes,bright_overshoot_pct,btb_drift,wtw_drift\n";
			f << row << "\n";
		}

		void MaybeDumpDiagnostic(const std::string& tag, const std::vector<float>& actual,
			const std::vector<float>& baseline, int w, int h, int speckX, int speckY, int edgeX, int edgeY)
		{
			const std::string dir = GetEnvString("VPV_SCALER_TEST_OUT_DIR");
			if (dir.empty())
				return;
			// Find worst-place absolute difference between actual and baseline
			int wx = w / 2, wy = h / 2;
			float bestDiff = -1.0f;
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
					const float d = std::fabs(actual[idx] - baseline[idx]);
					if (d > bestDiff)
					{
						bestDiff = d;
						wx = x;
						wy = y;
					}
				}
			}
			const int cw = (std::min)(32, w);
			const int ch = (std::min)(32, h);
			WritePpmRgb(dir + "\\" + tag + "_worst_actual.ppm", actual, w, h, ClampIdx(wx - cw / 2, w - cw + 1), ClampIdx(wy - ch / 2, h - ch + 1), cw, ch, 4);
			WritePpmRgb(dir + "\\" + tag + "_worst_base.ppm", baseline, w, h, ClampIdx(wx - cw / 2, w - cw + 1), ClampIdx(wy - ch / 2, h - ch + 1), cw, ch, 4);
			WritePpmRgb(dir + "\\" + tag + "_speck.ppm", actual, w, h, ClampIdx(speckX - cw / 2, w - cw + 1), ClampIdx(speckY - ch / 2, h - ch + 1), cw, ch, 4);
			WritePpmRgb(dir + "\\" + tag + "_edge.ppm", actual, w, h, ClampIdx(edgeX - cw / 2, w - cw + 1), ClampIdx(edgeY - ch / 2, h - ch + 1), cw, ch, 4);
		}

		// -----------------------------------------------------------------
		// GPU RAII & rendering helpers (matching AdaptiveScalingHookTests.cpp)
		// -----------------------------------------------------------------
		struct ScopedTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedTex() = default;
			ScopedTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedTex() { Reset(); }
			void Reset(pl_tex t = nullptr)
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
				tex = t;
			}
			ScopedTex(const ScopedTex&) = delete;
			ScopedTex& operator=(const ScopedTex&) = delete;
			ScopedTex(ScopedTex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.gpu = nullptr; o.tex = nullptr; }
			ScopedTex& operator=(ScopedTex&& o) noexcept
			{
				if (this != &o)
				{
					Reset();
					gpu = o.gpu;
					tex = o.tex;
					o.gpu = nullptr;
					o.tex = nullptr;
				}
				return *this;
			}
			operator pl_tex() const { return tex; }
		};

		struct ScopedUserHook
		{
			const pl_hook* hook = nullptr;
			ScopedUserHook() = default;
			explicit ScopedUserHook(const pl_hook* h) : hook(h) {}
			~ScopedUserHook() { Reset(); }
			void Reset(const pl_hook* h = nullptr)
			{
				if (hook)
					pl_mpv_user_shader_destroy(&hook);
				hook = h;
			}
			ScopedUserHook(const ScopedUserHook&) = delete;
			ScopedUserHook& operator=(const ScopedUserHook&) = delete;
		};

		struct ScopedModule
		{
			AdaptiveDownscale::Module& mod;
			explicit ScopedModule(AdaptiveDownscale::Module& m) : mod(m) {}
			~ScopedModule() { mod.Release(); }
			ScopedModule(const ScopedModule&) = delete;
			ScopedModule& operator=(const ScopedModule&) = delete;
		};

		double QueryLocalVramMb(ID3D11Device* device)
		{
			if (!device)
				return -1.0;
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
			if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev))) || !dxgiDev)
				return -1.0;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			if (FAILED(dxgiDev->GetAdapter(&adapter)) || !adapter)
				return -1.0;
			Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
			if (FAILED(adapter.As(&adapter3)) || !adapter3)
				return -1.0;
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
				return static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0);
			return -1.0;
		}

		// Synthesizes a multi-zone test pattern (float RGBA):
		//   Top-left:     1px & 2px bright specks on dark background
		//   Top-right:    slanted step edge chart (dark = 0.10, bright = 0.80, angle 0.2 rad)
		//   Bottom-left:  fine texture/grain + flat saturated colour patch (BT.709/BT.2020 red-orange)
		//   Bottom-right: BTB (< 0) and WTW (> 1) extended-range step patches
		std::vector<float> MakeMultiZonePattern(int w, int h, bool hdrPq, double panX, double panY,
			int& speckCenterX, int& speckCenterY, int& edgeCenterX, int& edgeCenterY)
		{
			std::vector<float> rgba(static_cast<size_t>(w) * h * 4, 1.0f);
			const int hw = w / 2;
			const int hh = h / 2;
			speckCenterX = hw / 2;
			speckCenterY = hh / 2;
			edgeCenterX = hw + hw / 2;
			edgeCenterY = hh / 2;
			const double btbCode = (40.0 - 64.0) / 876.0;    // -0.027397
			const double wtwCode = (980.0 - 64.0) / 876.0;   // +1.045662
			const double darkCode = 0.10;
			const double brightCode = 0.80;
			const double pqPeakVal = hdrPq ? RefLinToPq(1000.0 / 10000.0) : 1.0;
			const double pqBgVal = hdrPq ? 0.0 : 0.0;
			const double pqDark = hdrPq ? RefLinToPq(1.0 / 10000.0) : darkCode;
			const double pqBright = hdrPq ? RefLinToPq(400.0 / 10000.0) : brightCode;

			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double fx = static_cast<double>(x) + panX;
					const double fy = static_cast<double>(y) + panY;
					double r = 0.0, g = 0.0, b = 0.0;
					if (y < hh && x < hw)
					{
						// Top-left: dark field with isolated 1px and 2px bright specks
						r = g = b = pqBgVal;
						const double d1 = std::hypot(fx - (hw * 0.35), fy - (hh * 0.45));
						const double d2 = std::hypot(fx - (hw * 0.65), fy - (hh * 0.55));
						if (d1 < 0.7 || d2 < 1.1)
							r = g = b = pqPeakVal;
					}
					else if (y < hh && x >= hw)
					{
						// Top-right: slanted step edge chart (model.py / r5.py angle 0.2 rad)
						const double dist = (fx - (hw + hw * 0.5)) * std::cos(0.2) + (fy - (hh * 0.5)) * std::sin(0.2);
						const double a = (std::max)(0.0, (std::min)(1.0, dist + 0.5));
						const double v = hdrPq
							? RefLinToPq((1.0 - a) * RefPqToLin(pqDark) + a * RefPqToLin(pqBright))
							: RefLinToSrgb((1.0 - a) * RefSrgbToLin(darkCode) + a * RefSrgbToLin(brightCode));
						r = g = b = v;
					}
					else if (y >= hh && x < hw)
					{
						// Bottom-left: upper half fine texture, lower half flat saturated colour
						if (y < hh + hh / 2)
						{
							const double wave = 0.5 + 0.06 * std::sin(fx * 1.45) * std::cos(fy * 1.45);
							r = g = b = hdrPq ? RefLinToPq(RefPqToLin(wave)) : wave;
						}
						else
						{
							r = hdrPq ? 0.65 : 0.78;
							g = hdrPq ? 0.35 : 0.32;
							b = hdrPq ? 0.20 : 0.18;
						}
					}
					else
					{
						// Bottom-right: BTB (< 0) left, neutral mid center, WTW (> 1) right
						const int lx = x - hw;
						if (lx < hw / 3)
							r = g = b = hdrPq ? (-0.015) : btbCode;
						else if (lx < (2 * hw) / 3)
							r = g = b = 0.50;
						else
							r = g = b = hdrPq ? (1.015) : wtwCode;
					}
					const size_t o = (static_cast<size_t>(y) * w + x) * 4;
					rgba[o + 0] = static_cast<float>(r);
					rgba[o + 1] = static_cast<float>(g);
					rgba[o + 2] = static_cast<float>(b);
					rgba[o + 3] = 1.0f;
				}
			}
			return rgba;
		}

		// Extracts luma channel from float RGBA using BT.709 (SDR) or BT.2020 (HDR) weights
		std::vector<double> ExtractLuma(const std::vector<float>& rgba, int w, int h, bool bt2020)
		{
			const double kr = bt2020 ? 0.2627 : 0.2126;
			const double kg = bt2020 ? 0.6780 : 0.7152;
			const double kb = bt2020 ? 0.0593 : 0.0722;
			std::vector<double> y(static_cast<size_t>(w) * h, 0.0);
			for (size_t i = 0; i < y.size(); ++i)
				y[i] = kr * rgba[i * 4 + 0] + kg * rgba[i * 4 + 1] + kb * rgba[i * 4 + 2];
			return y;
		}

		ScopedTex CreateFloatTex(pl_gpu gpu, pl_fmt fmt, int w, int h, const float* initData, bool hostReadable)
		{
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.renderable = hostReadable;
			tp.host_readable = hostReadable;
			tp.initial_data = initData;
			ScopedTex tex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(tex.tex, L"pl_tex_create RGBA32F failed");
			return tex;
		}

		std::vector<float> DownloadFloatTex(pl_gpu gpu, pl_tex tex, int w, int h)
		{
			std::vector<float> px(static_cast<size_t>(w) * h * 4, 0.0f);
			pl_tex_transfer_params dl{};
			dl.tex = tex;
			dl.ptr = px.data();
			Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download RGBA32F failed");
			return px;
		}

		std::vector<float> RenderScene(TargetLutGpuFixture& fixture, pl_fmt rgba32f,
			pl_tex src, int dw, int dh,
			enum pl_color_transfer trc, enum pl_color_primaries prim,
			bool linearScaling, const pl_filter_config* downscaler, const pl_filter_config* upscaler,
			AdaptiveDownscale::Module* mod, const AdaptiveDownscale::Settings& st,
			uint64_t seq, const pl_hook* ssimHook,
			const AdaptiveDownscale::Upscale* upscaleOpt,
			const AdaptiveDownscale::Motion* motionOpt)
		{
			pl_gpu gpu = fixture.Gpu();
			ScopedTex dst = CreateFloatTex(gpu, rgba32f, dw, dh, nullptr, true);

			pl_frame image = TargetLutGpuFixture::MakeRgbFrame(src);
			pl_frame out = TargetLutGpuFixture::MakeRgbFrame(dst);
			image.color.transfer = out.color.transfer = trc;
			image.color.primaries = out.color.primaries = prim;
			image.repr.levels = out.repr.levels = PL_COLOR_LEVELS_FULL;
			if (trc == PL_COLOR_TRC_PQ)
			{
				image.color.hdr.min_luma = out.color.hdr.min_luma = PL_COLOR_HDR_BLACK;
				image.color.hdr.max_luma = out.color.hdr.max_luma = 10000.0f;
			}

			pl_render_params params = pl_render_default_params;
			params.dither_params = nullptr;
			params.error_diffusion = nullptr;
			params.peak_detect_params = nullptr;
			params.disable_linear_scaling = !linearScaling;
			if (downscaler) params.downscaler = downscaler;
			if (upscaler) params.upscaler = upscaler;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			params.fbo_float32 = true;
#endif
			std::vector<const pl_hook*> hooks;
			if (mod)
			{
				mod->SetFrame(st, seq, 1.0f / 24.0f);
				mod->SetSourceDownscales(upscaleOpt == nullptr || !upscaleOpt->on);
				if (upscaleOpt)
					mod->SetUpscale(*upscaleOpt);
				else
					mod->SetUpscale(AdaptiveDownscale::Upscale());
				if (motionOpt)
					mod->SetMotion(*motionOpt);
				else
					mod->ClearMotion();
				hooks.push_back(mod->Measure());
			}
			if (ssimHook)
				hooks.push_back(ssimHook);
			if (mod)
				hooks.push_back(mod->Blend());
			params.hooks = hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());

			const bool ok = pl_render_image(fixture.Renderer(), &image, &out, &params);
			pl_gpu_finish(gpu);
			Assert::IsTrue(ok, L"pl_render_image failed");
			return DownloadFloatTex(gpu, dst, dw, dh);
		}

		void AssertAllFinite(const std::vector<float>& px, const wchar_t* msg)
		{
			for (size_t i = 0; i < px.size(); ++i)
				Assert::IsTrue(std::isfinite(px[i]), msg);
		}

		double MeanAbsDiff(const std::vector<float>& a, const std::vector<float>& b)
		{
			Assert::AreEqual(a.size(), b.size());
			double sum = 0.0;
			size_t cnt = 0;
			for (size_t i = 0; i < a.size(); i += 4)
			{
				for (int c = 0; c < 3; ++c)
				{
					sum += std::fabs(static_cast<double>(a[i + c]) - static_cast<double>(b[i + c]));
					++cnt;
				}
			}
			return cnt > 0 ? sum / static_cast<double>(cnt) : 0.0;
		}
	}

	// =========================================================================
	// 1. CPU reference & contract tests (Category: Cpu)
	// =========================================================================
	TEST_CLASS(HybridScalerTestBuildCpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(KernelTableKaiser8AndLanczos115MatchIndependentRef)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(KernelTableKaiser8AndLanczos115MatchIndependentRef)
		{
			// Table size must remain 10 unchanged.
			Assert::AreEqual<size_t>(10, ScalerKernels::Table().size(), L"KernelTable::Table().size() must stay 10");

			// ParseToken aliases for Kaiser-windowed sinc ks4@.95,5.
			ScalerKernels::Spec ksA, ksB, ksBad;
			Assert::IsTrue(ScalerKernels::ParseToken("ks4_95_5", ksA), L"ParseToken('ks4_95_5') failed");
			Assert::IsTrue(ScalerKernels::ParseToken("kaiser4_95_5", ksB), L"ParseToken('kaiser4_95_5') failed");
			Assert::IsFalse(ScalerKernels::ParseToken("ks4_99_99", ksBad), L"negative control: unknown ks token must fail");

			for (const ScalerKernels::Spec* s : { &ksA, &ksB })
			{
				Assert::AreEqual(static_cast<int>(ScalerKernels::Kind::KaiserSinc), static_cast<int>(s->kind));
				Assert::AreEqual(4, s->radius);
				Assert::AreEqual(0.95, s->cut, 1e-12);
				Assert::AreEqual(5.0, s->beta, 1e-12);
				Assert::AreEqual(4.0, ScalerKernels::Radius(*s), 1e-12);
				Assert::AreEqual(0.0, ScalerKernels::Weight(*s, 4.0), 1e-15, L"support boundary must be 0");
				Assert::AreEqual(0.0, ScalerKernels::Weight(*s, 4.5), 1e-15, L"outside support must be 0");
			}

			// Symmetry and exact match vs independent RefKaiserSinc.
			for (int i = -40; i <= 40; ++i)
			{
				const double x = static_cast<double>(i) * 0.1;
				const double got = ScalerKernels::Weight(ksA, x);
				const double gotNeg = ScalerKernels::Weight(ksA, -x);
				const double ref = RefKaiserSinc(x, 4.0, 0.95, 5.0);
				Assert::AreEqual(got, gotNeg, 1e-15, L"Kaiser8 weight must be even-symmetric");
				Assert::AreEqual(ref, got, 1e-12, L"Kaiser8 weight must match independent lib.py formula");
			}

			// Partition of unity on 2x upscale phases (-0.25 and +0.25).
			for (double phase : { -0.25, 0.25 })
			{
				const ScalerKernels::PhaseTaps pt = ScalerKernels::Phase(ksA, phase);
				double sum = 0.0;
				for (float t : pt.taps)
					sum += static_cast<double>(t);
				Assert::AreEqual(1.0, sum, 1e-5, L"Kaiser8 2x phase taps must sum to 1");
			}

			// Lanczos3 dilated 1.15 exact radius 3.45 and weight match vs independent RefStretchedLanczos3.
			ScalerKernels::Spec s115;
			s115.kind = ScalerKernels::Kind::Lanczos;
			s115.radius = 3;
			s115.blur = 1.15;
			Assert::AreEqual(3.45, ScalerKernels::Radius(s115), 1e-12, L"S1.15 radius must be 3.45");
			Assert::AreEqual(0.0, ScalerKernels::Weight(s115, 3.45), 1e-15);
			for (int i = -34; i <= 34; ++i)
			{
				const double x = static_cast<double>(i) * 0.1;
				const double got = ScalerKernels::Weight(s115, x);
				const double ref = RefStretchedLanczos3(x, 1.15);
				Assert::AreEqual(ref, got, 1e-12, L"S1.15 weight must match independent stretched Lanczos3");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(FixedShrinkGivebackReferenceMatchesPythonFormula)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FixedShrinkGivebackReferenceMatchesPythonFormula)
		{
			// Synthetic 1px & 2px bright specks on black background (96x64 -> 64x42, ~1.5x shrink).
			const int sw = 96, sh = 64, dw = 64, dh = 42;
			std::vector<double> c(static_cast<size_t>(sw) * sh, 0.0);
			std::vector<double> p(static_cast<size_t>(sw) * sh, 0.0);
			// 1px speck at (24, 24) and 2x2 speck at (64..65, 36..37)
			c[static_cast<size_t>(24) * sw + 24] = 1.0;
			for (int dy = 0; dy < 2; ++dy)
				for (int dx = 0; dx < 2; ++dx)
					c[static_cast<size_t>(36 + dy) * sw + (64 + dx)] = 1.0;
			for (size_t i = 0; i < c.size(); ++i)
				p[i] = RefSrgbToLin(c[i]);

			const std::vector<double> L = RefOrtho2D(p, sw, sh, dw, dh, RefKernelKind::Lanczos3Stretched, 3.0, 1.15);
			const std::vector<double> gCode = RefOrtho2D(c, sw, sh, dw, dh, RefKernelKind::Lanczos3Stretched, 3.0, 1.15);
			std::vector<double> G(gCode.size(), 0.0), lo, hi;
			RefLocalRange2D(p, sw, sh, dw, dh, 1.5, lo, hi);
			for (size_t i = 0; i < gCode.size(); ++i)
				G[i] = (std::max)(lo[i], (std::min)(hi[i], RefSrgbToLin(gCode[i])));

			const std::vector<double> gb = RefGiveback(G, L, lo, hi, dw, dh, 1);

			// Total light checks (source total scaled by (dw*dh)/(sw*sh)).
			double srcEnergy = 0.0, lEnergy = 0.0, gEnergy = 0.0, gbEnergy = 0.0;
			double minUnclampedL = 0.0, maxDarkUndershootGb = 0.0;
			for (double v : p) srcEnergy += v;
			for (size_t i = 0; i < gb.size(); ++i)
			{
				lEnergy += L[i];
				gEnergy += G[i];
				gbEnergy += gb[i];
				minUnclampedL = (std::min)(minUnclampedL, L[i]);
				maxDarkUndershootGb = (std::max)(maxDarkUndershootGb, lo[i] - gb[i]);
			}
			const double expectedOutEnergy = srcEnergy * (static_cast<double>(dw) * dh) / (static_cast<double>(sw) * sh);
			const double gbRelErr = std::fabs(gbEnergy - expectedOutEnergy) / expectedOutEnergy;
			const double gRelErr = std::fabs(gEnergy - expectedOutEnergy) / expectedOutEnergy;

			// Giveback preserves speck light within 0.5% and has zero dark undershoot.
			Assert::IsTrue(gbRelErr <= 0.005, L"FixedShrink giveback must preserve speck total light within 0.5%");
			Assert::AreEqual(0.0, maxDarkUndershootGb, 1e-12, L"FixedShrink giveback dark-side undershoot must be 0");

			// In-test negative control 1: code-value-only shrink without giveback dims specks severely.
			Assert::IsTrue(gRelErr > 0.15, L"negative control: code-value shrink without giveback must lose >15% of speck light");

			// In-test negative control 2: unclamped linear S1.15 has severe dark-side undershoot.
			Assert::IsTrue(minUnclampedL < -0.005, L"negative control: unclamped S1.15 linear shrink must show dark undershoot");

			// Verify GivebackPixel helper matches b_unclipped - G_clip formula and clamps ratio to [-0.5, 3.0].
			const double outLoClamp = AdaptiveDownscale::HybridScalerArm::GivebackPixel(0.4, -10.0, 1.0, 0.0, 1.0);
			Assert::AreEqual(0.4 + 0.4 * (-0.5), outLoClamp, 1e-12, L"giveback ratio must clamp at -0.5");
			const double outHiClamp = AdaptiveDownscale::HybridScalerArm::GivebackPixel(0.2, 100.0, 1.0, 0.0, 1.0);
			Assert::AreEqual(0.2 + 0.2 * 3.0, outHiClamp, 1e-12, L"giveback ratio must clamp at +3.0");
			// Verify eps guard 1e-5
			const double outEps = AdaptiveDownscale::HybridScalerArm::GivebackPixel(0.2, 1e-5, 0.0, 0.0, 1.0);
			Assert::AreEqual(0.2 + 0.2 * 1.0, outEps, 1e-12, L"giveback denom must floor at 1e-5");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SdrAndHdrPqTransferAndBtbWtwMath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SdrAndHdrPqTransferAndBtbWtwMath)
		{
			namespace H = AdaptiveDownscale::HybridScalerArm;
			Assert::AreEqual(203.0 / 10000.0, H::kPqRefWhiteScale, 1e-15, L"PQ ref white scale must be exact 203/10000");

			for (int i = 0; i <= 100; ++i)
			{
				const double v = static_cast<double>(i) / 100.0;
				Assert::AreEqual(RefSrgbToLin(v), H::LinearSrgb(v), 1e-12, L"LinearSrgb mismatch vs independent ref");
				Assert::AreEqual(RefLinToSrgb(v), H::EncodeSrgb(v), 1e-12, L"EncodeSrgb mismatch vs independent ref");
				Assert::AreEqual(v, H::EncodeSrgb(H::LinearSrgb(v)), 1e-12, L"sRGB round-trip drift");
				Assert::AreEqual(RefPqToLin(v), H::LinearPq(v), 1e-12, L"LinearPq mismatch vs independent ref");
				Assert::AreEqual(RefLinToPq(v), H::EncodePq(v), 1e-12, L"EncodePq mismatch vs independent ref");
				Assert::AreEqual(v, H::EncodePq(H::LinearPq(v)), 1e-12, L"PQ round-trip drift");
			}

			// BTB (10-bit code 40) and WTW (10-bit code 980) carry math verification.
			const double btb = (40.0 - 64.0) / 876.0;
			const double wtw = (980.0 - 64.0) / 876.0;
			Assert::IsTrue(btb < 0.0 && wtw > 1.0);
			const double btbClip = (std::max)(0.0, (std::min)(1.0, btb));
			const double btbCarry = btb - btbClip;
			Assert::AreEqual(0.0, btbClip, 1e-15);
			Assert::AreEqual(btb, btbCarry, 1e-15);
			Assert::AreEqual(0.0, H::LinearSrgb(btb), 1e-15, L"BTB must clamp at 0 in EOTF");
			const double wtwClip = (std::max)(0.0, (std::min)(1.0, wtw));
			const double wtwCarry = wtw - wtwClip;
			Assert::AreEqual(1.0, wtwClip, 1e-15);
			Assert::AreEqual(wtw - 1.0, wtwCarry, 1e-15);
			Assert::AreEqual(wtw, wtwClip + wtwCarry, 1e-15);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TestArmDefaultsOffAndDoesNotAlterSettings)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TestArmDefaultsOffAndDoesNotAlterSettings)
		{
			AdaptiveDownscale::Module mod;
			Assert::AreEqual(static_cast<int>(AdaptiveDownscale::TestArm::Off), static_cast<int>(mod.TestArm()),
				L"Module must default to TestArm::Off");
			const uint64_t genOff0 = mod.StateGeneration();

			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::FixedShrink);
			const uint64_t genFixed = mod.StateGeneration();
			Assert::AreNotEqual(genOff0, genFixed, L"FixedShrink must change StateGeneration()");

			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Kaiser8EnlargeHybrid);
			const uint64_t genHyb = mod.StateGeneration();
			Assert::AreNotEqual(genOff0, genHyb);
			Assert::AreNotEqual(genFixed, genHyb);

			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Kaiser8EnlargePure);
			const uint64_t genPure = mod.StateGeneration();
			Assert::AreNotEqual(genOff0, genPure);
			Assert::AreNotEqual(genFixed, genPure);
			Assert::AreNotEqual(genHyb, genPure);

			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Off);
			Assert::AreEqual(genOff0, mod.StateGeneration(), L"Restoring TestArm::Off must restore bit-identical StateGeneration()");
		}
	};

	// =========================================================================
	// 2. Real-renderer GPU tests (Category: GpuWarp)
	// =========================================================================
	TEST_CLASS(HybridScalerTestBuildGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FixedShrinkRealRendererSdrParityAndMarks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FixedShrinkRealRendererSdrParityAndMarks)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP device creation failed");
			pl_gpu gpu = fixture.Gpu();
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba32f, L"RGBA32F format required");

			const std::string ssimSrc = LoadBundledShader("SSimDownscaler.glsl");
			Assert::IsFalse(ssimSrc.empty(), L"SSimDownscaler.glsl missing");
			ScopedUserHook ssim(pl_mpv_user_shader_parse(gpu, ssimSrc.data(), ssimSrc.size()));
			Assert::IsNotNull(ssim.hook, L"Failed to parse SSimDownscaler.glsl");

			// Exact 1.5x downscale on both axes (matches 3840x2160 -> 2560x1440 ratio).
			const int sw = 240, sh = 144, dw = 160, dh = 96;
			int spX = 0, spY = 0, edX = 0, edY = 0;
			const std::vector<float> sceneData = MakeMultiZonePattern(sw, sh, false, 0.0, 0.0, spX, spY, edX, edY);
			ScopedTex scene = CreateFloatTex(gpu, rgba32f, sw, sh, sceneData.data(), false);

			// Live high-speed motion field proving FixedShrink ignores vectors and forces motion to 0.
			const int bw = sw / 16, bh = sh / 16;
			std::vector<float> fieldData(static_cast<size_t>(bw) * bh * 4, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				fieldData[i * 4 + 0] = 30.0f;
				fieldData[i * 4 + 1] = 12.0f;
				fieldData[i * 4 + 2] = 1.0f;
			}
			ScopedTex fieldTex = CreateFloatTex(gpu, rgba32f, bw, bh, fieldData.data(), false);
			const float trustOne[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
			ScopedTex trustTex = CreateFloatTex(gpu, rgba32f, 1, 1, trustOne, false);
			AdaptiveDownscale::Motion motion;
			motion.field = fieldTex;
			motion.frameTrust = trustTex;
			motion.minTrustedShare = 0.25f;
			motion.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			AdaptiveDownscale::Settings st;
			st.wBase = 0.2f;
			st.grainFloor = 1.0f;
			st.motionStrength = 1.0f;
			st.antiring = 0.0f; // Negative control: unclamped Today polar shrink exhibits dark undershoot.

			AdaptiveDownscale::Module mod;
			ScopedModule modGuard(mod);

			// FixedShrink with live motion vectors (linearScaling=true -> libplacebo linearizes SRGB before PRE_KERNEL
			// and re-encodes to SRGB on output into dst; BTB/WTW verified directly below in both code and linear domains).
			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Off);
			const std::vector<float> todayOut = RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, true, &pl_filter_mitchell, nullptr,
				&mod, st, 1, ssim.hook, nullptr, &motion);
			Assert::IsTrue(mod.Active() && mod.Failures() == 0);
			Assert::AreEqual(static_cast<int>(AdaptiveDownscale::MotionState::Used),
				static_cast<int>(mod.LastMotionState()), L"negative control: Today must consume live motion vectors");
			AssertAllFinite(todayOut, L"Today SDR output must be finite");

			// FixedShrink with live motion vectors.
			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::FixedShrink);
			const std::vector<float> fixedWithMotion = RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, true, &pl_filter_mitchell, nullptr,
				&mod, st, 2, ssim.hook, nullptr, &motion);
			Assert::IsTrue(mod.Active() && mod.Failures() == 0);
			Assert::AreEqual(static_cast<int>(AdaptiveDownscale::MotionState::Off),
				static_cast<int>(mod.LastMotionState()), L"FixedShrink must ignore live motion vectors (force motion=0)");
			AssertAllFinite(fixedWithMotion, L"FixedShrink SDR output must be finite");

			// FixedShrink with motionStrength=0 and no vectors must be bit-identical.
			AdaptiveDownscale::Settings stNoMotion = st;
			stNoMotion.motionStrength = 0.0f;
			const std::vector<float> fixedNoMotion = RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, true, &pl_filter_mitchell, nullptr,
				&mod, stNoMotion, 3, ssim.hook, nullptr, nullptr);
			Assert::AreEqual(0.0, MeanAbsDiff(fixedWithMotion, fixedNoMotion), 0.0,
				L"FixedShrink output must be bit-identical with and without live motion vectors");

			// Must be distinct from Today.
			Assert::IsTrue(MeanAbsDiff(fixedWithMotion, todayOut) > 1e-4,
				L"FixedShrink must produce measurably distinct output from Today");

			// Verify independent s5.py reference in sRGB code space (matching pl_render_image's encoded dst).
			const std::vector<double> srcLumaCode = ExtractLuma(sceneData, sw, sh, false);
			std::vector<double> srcClippedLin(srcLumaCode.size(), 0.0);
			std::vector<double> srcClippedCode(srcLumaCode.size(), 0.0);
			std::vector<double> srcCarryLin(srcLumaCode.size(), 0.0);
			for (size_t i = 0; i < srcLumaCode.size(); ++i)
			{
				const double c = (std::max)(0.0, (std::min)(1.0, srcLumaCode[i]));
				srcClippedCode[i] = c;
				srcClippedLin[i] = RefSrgbToLin(c);
				// Extended linear toe / carry outside [0, 1]
				srcCarryLin[i] = (srcLumaCode[i] < 0.0) ? (srcLumaCode[i] / 12.92) : (srcLumaCode[i] > 1.0 ? (srcLumaCode[i] - 1.0) : 0.0);
			}
			const std::vector<double> refL = RefOrtho2D(srcClippedLin, sw, sh, dw, dh, RefKernelKind::Lanczos3Stretched, 3.0, 1.15);
			const std::vector<double> refGCode = RefOrtho2D(srcClippedCode, sw, sh, dw, dh, RefKernelKind::Lanczos3Stretched, 3.0, 1.15);
			std::vector<double> refLo, refHi, refG(refL.size(), 0.0);
			RefLocalRange2D(srcClippedLin, sw, sh, dw, dh, 1.5, refLo, refHi);
			for (size_t i = 0; i < refL.size(); ++i)
				refG[i] = (std::max)(refLo[i], (std::min)(refHi[i], RefSrgbToLin(refGCode[i])));
			const std::vector<double> refGb = RefGiveback(refG, refL, refLo, refHi, dw, dh, 1);

			// Check dark-side undershoot on the slanted step edge (top-right quadrant interior, sRGB code units).
			double maxFixedUndershoot = 0.0;
			double maxTodayUndershoot = 0.0;
			const double darkCode = 0.10;
			for (int y = 6; y < dh / 2 - 6; ++y)
			{
				for (int x = dw / 2 + 6; x < dw - 6; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * dw + x) * 4;
					maxFixedUndershoot = (std::max)(maxFixedUndershoot, darkCode - fixedWithMotion[idx]);
					maxTodayUndershoot = (std::max)(maxTodayUndershoot, darkCode - todayOut[idx]);
				}
			}
			Assert::IsTrue(maxFixedUndershoot <= 1e-3, L"FixedShrink must have zero dark-side undershoot on step edge");
			Assert::IsTrue(maxTodayUndershoot > maxFixedUndershoot, L"negative control: unclamped Today must undershoot more than FixedShrink");

			// Check speck total linear light preservation in top-left quadrant (where background is 0).
			double srcSpeckSum = 0.0, fixedSpeckSum = 0.0;
			for (int y = 0; y < sh / 2; ++y)
				for (int x = 0; x < sw / 2; ++x)
					srcSpeckSum += RefSrgbToLin(sceneData[(static_cast<size_t>(y) * sw + x) * 4]);
			for (int y = 0; y < dh / 2; ++y)
				for (int x = 0; x < dw / 2; ++x)
					fixedSpeckSum += RefSrgbToLin((std::max)(0.0f, fixedWithMotion[(static_cast<size_t>(y) * dw + x) * 4]));
			const double expectedSpeckSum = srcSpeckSum * (static_cast<double>(dw) * dh) / (static_cast<double>(sw) * sh);
			const double speckErr = std::fabs(fixedSpeckSum - expectedSpeckSum) / (std::max)(expectedSpeckSum, 1e-6);
			Assert::IsTrue(speckErr <= 0.05, L"FixedShrink GPU must preserve bright speck total linear light within 5%");

			// Check BTB (< 0) and WTW (> 1) patches in bottom-right interior remain unclipped in gamma-light render path.
			const std::vector<float> fixedGamma = RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, false, &pl_filter_mitchell, nullptr,
				&mod, stNoMotion, 4, ssim.hook, nullptr, nullptr);
			AssertAllFinite(fixedGamma, L"FixedShrink SDR gamma-light output must be finite");
			std::vector<double> srcCarryCode(srcLumaCode.size(), 0.0);
			for (size_t i = 0; i < srcLumaCode.size(); ++i)
				srcCarryCode[i] = srcLumaCode[i] - srcClippedCode[i];
			const std::vector<double> refCarryOut = RefOrtho2D(srcCarryCode, sw, sh, dw, dh, RefKernelKind::Area, 0.5);
			int btbOk = 0, wtwOk = 0;
			for (int y = dh / 2 + 8; y < dh - 8; ++y)
			{
				for (int x = dw / 2 + 4; x < dw - 4; ++x)
				{
					const size_t o = static_cast<size_t>(y) * dw + x;
					const double expected = RefLinToSrgb(refGb[o]) + refCarryOut[o];
					const double got = fixedGamma[o * 4];
					if (x < dw / 2 + dw / 6 - 4)
					{
						Assert::IsTrue(got < 0.0, L"FixedShrink must preserve BTB (< 0) unclipped");
						Assert::AreEqual(expected, got, 2e-3, L"BTB patch mismatch vs independent carry ref");
						++btbOk;
					}
					else if (x > dw / 2 + (2 * dw) / 6 + 4)
					{
						Assert::IsTrue(got > 1.0, L"FixedShrink must preserve WTW (> 1) unclipped");
						Assert::AreEqual(expected, got, 2e-3, L"WTW patch mismatch vs independent carry ref");
						++wtwOk;
					}
				}
			}
			Assert::IsTrue(btbOk > 0 && wtwOk > 0);

			// Multi-frame slow exact-pan sequence (3 frames, 0.5 output px/frame = 0.75 src px/frame).
			double prevMean = 0.0;
			for (int f = 0; f < 3; ++f)
			{
				int sx, sy, ex, ey;
				const std::vector<float> panData = MakeMultiZonePattern(sw, sh, false, 0.75 * f, 0.28 * f, sx, sy, ex, ey);
				ScopedTex panTex = CreateFloatTex(gpu, rgba32f, sw, sh, panData.data(), false);
				const std::vector<float> panOut = RenderScene(fixture, rgba32f, panTex, dw, dh,
					PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, true, &pl_filter_mitchell, nullptr,
					&mod, stNoMotion, static_cast<uint64_t>(10 + f), ssim.hook, nullptr, nullptr);
				AssertAllFinite(panOut, L"FixedShrink slow-pan frame must be finite");
				double sum = 0.0;
				for (size_t i = 0; i < panOut.size(); i += 4)
					sum += panOut[i];
				const double mean = sum / static_cast<double>(dw * dh);
				if (f > 0)
					Assert::IsTrue(std::fabs(mean - prevMean) < 0.02, L"FixedShrink slow-pan mean brightness must remain temporally stable");
				prevMean = mean;
			}

			MaybeDumpDiagnostic("fixed_shrink_sdr", fixedWithMotion, todayOut, dw, dh,
				(spX * dw) / sw, (spY * dh) / sh, (edX * dw) / sw, (edY * dh) / sh);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(FixedShrinkRealRendererHdrPqParityAndBtbWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FixedShrinkRealRendererHdrPqParityAndBtbWtw)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP device creation failed");
			pl_gpu gpu = fixture.Gpu();
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba32f);

			const std::string ssimSrc = LoadBundledShader("SSimDownscaler.glsl");
			ScopedUserHook ssim(pl_mpv_user_shader_parse(gpu, ssimSrc.data(), ssimSrc.size()));
			Assert::IsNotNull(ssim.hook);

			const int sw = 240, sh = 144, dw = 160, dh = 96;
			int spX = 0, spY = 0, edX = 0, edY = 0;
			const std::vector<float> sceneData = MakeMultiZonePattern(sw, sh, true, 0.0, 0.0, spX, spY, edX, edY);
			ScopedTex scene = CreateFloatTex(gpu, rgba32f, sw, sh, sceneData.data(), false);

			AdaptiveDownscale::Settings st;
			st.wBase = 0.2f;
			st.grainFloor = 1.0f;
			st.motionStrength = 0.0f;

			AdaptiveDownscale::Module mod;
			ScopedModule modGuard(mod);
			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Off);
			const std::vector<float> todayHdr = RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_PQ, PL_COLOR_PRIM_BT_2020, true, &pl_filter_mitchell, nullptr,
				&mod, st, 1, ssim.hook, nullptr, nullptr);
			AssertAllFinite(todayHdr, L"Today HDR PQ output must be finite");

			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::FixedShrink);
			const std::vector<float> fixedHdr = RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_PQ, PL_COLOR_PRIM_BT_2020, true, &pl_filter_mitchell, nullptr,
				&mod, st, 2, ssim.hook, nullptr, nullptr);
			Assert::IsTrue(mod.Active() && mod.Failures() == 0);
			AssertAllFinite(fixedHdr, L"FixedShrink HDR PQ output must be finite");

			// BTB (< 0) and WTW (> 1) preserved in bottom-right interior.
			bool sawBtb = false, sawWtw = false;
			for (int y = dh / 2 + 8; y < dh - 8; ++y)
			{
				for (int x = dw / 2 + 4; x < dw - 4; ++x)
				{
					const float v = fixedHdr[(static_cast<size_t>(y) * dw + x) * 4];
					if (x < dw / 2 + dw / 6 - 4)
					{
						Assert::IsTrue(v < 0.0f, L"FixedShrink HDR PQ must preserve BTB (< 0)");
						sawBtb = true;
					}
					else if (x > dw / 2 + (2 * dw) / 6 + 4)
					{
						Assert::IsTrue(v > 1.0f, L"FixedShrink HDR PQ must preserve WTW (> 1)");
						sawWtw = true;
					}
				}
			}
			Assert::IsTrue(sawBtb && sawWtw);

			// Zero dark undershoot on HDR PQ step edge (dark floor = 1 nit -> PQ code ~0.1499).
			const double darkPq = RefLinToPq(1.0 / 10000.0);
			double maxUnder = 0.0;
			for (int y = 6; y < dh / 2 - 6; ++y)
				for (int x = dw / 2 + 6; x < dw - 6; ++x)
					maxUnder = (std::max)(maxUnder, darkPq - fixedHdr[(static_cast<size_t>(y) * dw + x) * 4]);
			Assert::IsTrue(maxUnder <= 1e-3, L"FixedShrink HDR PQ must not undershoot below dark edge floor");

			// Bright HDR speck energy preserved on black background.
			double srcSum = 0.0, dstSum = 0.0;
			for (int y = 0; y < sh / 2; ++y)
				for (int x = 0; x < sw / 2; ++x)
					srcSum += RefPqToLin(sceneData[(static_cast<size_t>(y) * sw + x) * 4]);
			for (int y = 0; y < dh / 2; ++y)
				for (int x = 0; x < dw / 2; ++x)
					dstSum += RefPqToLin((std::max)(0.0f, fixedHdr[(static_cast<size_t>(y) * dw + x) * 4]));
			const double expected = srcSum * (static_cast<double>(dw) * dh) / (static_cast<double>(sw) * sh);
			const double relErr = std::fabs(dstSum - expected) / (std::max)(expected, 1e-9);
			Assert::IsTrue(relErr <= 0.08, L"FixedShrink HDR PQ must preserve speck linear light");

			MaybeDumpDiagnostic("fixed_shrink_hdr_pq", fixedHdr, todayHdr, dw, dh,
				(spX * dw) / sw, (spY * dh) / sh, (edX * dw) / sw, (edY * dh) / sh);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Kaiser8EnlargeRealRendererSdrAndHdrParityAndMarks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Kaiser8EnlargeRealRendererSdrAndHdrParityAndMarks)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP device creation failed");
			pl_gpu gpu = fixture.Gpu();
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba32f);

			const int sw = 128, sh = 96, dw = 256, dh = 192; // exact 2x upscale (1080p -> 4K ratio)
			int spX = 0, spY = 0, edX = 0, edY = 0;
			const std::vector<float> sdrData = MakeMultiZonePattern(sw, sh, false, 0.0, 0.0, spX, spY, edX, edY);
			ScopedTex sdrSrc = CreateFloatTex(gpu, rgba32f, sw, sh, sdrData.data(), false);

			// Live high-speed motion vectors proving Kaiser8Enlarge* ignores vectors (forces motion=0).
			const int bw = sw / 16, bh = sh / 16;
			std::vector<float> fieldData(static_cast<size_t>(bw) * bh * 4, 0.0f);
			for (size_t i = 0; i < static_cast<size_t>(bw) * bh; ++i)
			{
				fieldData[i * 4 + 0] = 24.0f;
				fieldData[i * 4 + 1] = -10.0f;
				fieldData[i * 4 + 2] = 1.0f;
			}
			ScopedTex fieldTex = CreateFloatTex(gpu, rgba32f, bw, bh, fieldData.data(), false);
			const float trustOne[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
			ScopedTex trustTex = CreateFloatTex(gpu, rgba32f, 1, 1, trustOne, false);
			AdaptiveDownscale::Motion motion;
			motion.field = fieldTex;
			motion.frameTrust = trustTex;
			motion.minTrustedShare = 0.25f;
			motion.sourceCrop = { 0.0f, 0.0f, static_cast<float>(sw), static_cast<float>(sh) };

			AdaptiveDownscale::Upscale up;
			up.on = true;
			up.wBase = 1.0f;
			up.nativeWidth = static_cast<float>(sw);
			up.nativeHeight = static_cast<float>(sh);
			up.hasSafeFilter = true;
			up.safeFilter = ScalerKernels::DefaultAliasSafe();

			AdaptiveDownscale::Settings st;
			st.grainFloor = 1.0f;
			st.motionStrength = 1.0f;
			AdaptiveDownscale::Settings stNoMotion = st;
			stNoMotion.motionStrength = 0.0f;

			AdaptiveDownscale::Module mod;
			ScopedModule modGuard(mod);

			// In-test negative control: Today (TestArm::Off).
			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Off);
			const std::vector<float> todayUp = RenderScene(fixture, rgba32f, sdrSrc, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, false, nullptr, &pl_filter_ewa_lanczossharp,
				&mod, st, 1, nullptr, &up, &motion);
			AssertAllFinite(todayUp, L"Today enlarge output must be finite");

			// Pure arm (k4ar): ks4@.95,5 + ar=0.5 in gamma domain (disable_linear_scaling=true).
			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Kaiser8EnlargePure);
			const std::vector<float> pureWithMotion = RenderScene(fixture, rgba32f, sdrSrc, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, false, nullptr, &pl_filter_ewa_lanczossharp,
				&mod, st, 2, nullptr, &up, &motion);
			Assert::AreEqual(static_cast<int>(AdaptiveDownscale::MotionState::Off),
				static_cast<int>(mod.LastMotionState()), L"Kaiser8EnlargePure must force motion=0");
			AssertAllFinite(pureWithMotion, L"Kaiser8EnlargePure output must be finite");

			const std::vector<float> pureNoMotion = RenderScene(fixture, rgba32f, sdrSrc, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, false, nullptr, &pl_filter_ewa_lanczossharp,
				&mod, stNoMotion, 3, nullptr, &up, nullptr);
			Assert::AreEqual(0.0, MeanAbsDiff(pureWithMotion, pureNoMotion), 0.0,
				L"Kaiser8EnlargePure must be bit-identical with and without motion vectors");

			// Hybrid arm (stN): Catmull-Rom + w*(k4ar - Catmull-Rom).
			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Kaiser8EnlargeHybrid);
			const std::vector<float> hybridWithMotion = RenderScene(fixture, rgba32f, sdrSrc, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, false, nullptr, &pl_filter_ewa_lanczossharp,
				&mod, st, 4, nullptr, &up, &motion);
			Assert::AreEqual(static_cast<int>(AdaptiveDownscale::MotionState::Off),
				static_cast<int>(mod.LastMotionState()), L"Kaiser8EnlargeHybrid must force motion=0");
			AssertAllFinite(hybridWithMotion, L"Kaiser8EnlargeHybrid output must be finite");

			// Independent CPU reference parity for Pure k4ar (ks4@.95,5, ar=0.5) AND negative control ar=0.0.
			const std::vector<double> srcLuma = ExtractLuma(sdrData, sw, sh, false);
			const std::vector<double> refK4Ar05 = RefOrtho2D(srcLuma, sw, sh, dw, dh, RefKernelKind::KaiserSinc, 4.0, 1.0, 0.95, 5.0, 0.5);
			const std::vector<double> refK4Ar00 = RefOrtho2D(srcLuma, sw, sh, dw, dh, RefKernelKind::KaiserSinc, 4.0, 1.0, 0.95, 5.0, 0.0);

			// Verify parity on GPU Kaiser8EnlargePure vs independent CPU k4ar (ar=0.5).
			double maxParityErr = 0.0;
			double ringAr05 = 0.0, ringAr00 = 0.0;
			for (int y = 8; y < dh / 2 - 8; ++y)
			{
				for (int x = dw / 2 + 8; x < dw - 8; ++x)
				{
					const size_t o = static_cast<size_t>(y) * dw + x;
					maxParityErr = (std::max)(maxParityErr, std::fabs(pureWithMotion[o * 4] - refK4Ar05[o]));
					ringAr05 = (std::max)(ringAr05, (std::max)(0.10 - pureWithMotion[o * 4], pureWithMotion[o * 4] - 0.80));
					ringAr00 = (std::max)(ringAr00, (std::max)(0.10 - refK4Ar00[o], refK4Ar00[o] - 0.80));
				}
			}
			Assert::IsTrue(maxParityErr <= 2e-3, L"Kaiser8EnlargePure GPU must match independent ks4@.95,5 ar=0.5 CPU ref");
			// In-test negative control: ar=0.0 must ring strictly MORE than ar=0.5 on slanted step edge.
			Assert::IsTrue(ringAr00 > ringAr05 + 0.005, L"negative control: ar=0.0 must ring strictly more than ar=0.5");
			Assert::IsTrue(MeanAbsDiff(pureWithMotion, todayUp) > 1e-4, L"Kaiser8EnlargePure must differ from Today polar");

			// Flat BTB/WTW preservation check on Pure and Hybrid.
			for (int y = dh / 2 + 12; y < dh - 12; ++y)
			{
				const float btbP = pureWithMotion[(static_cast<size_t>(y) * dw + dw / 2 + 10) * 4];
				const float wtwP = pureWithMotion[(static_cast<size_t>(y) * dw + dw - 10) * 4];
				const float btbH = hybridWithMotion[(static_cast<size_t>(y) * dw + dw / 2 + 10) * 4];
				const float wtwH = hybridWithMotion[(static_cast<size_t>(y) * dw + dw - 10) * 4];
				Assert::IsTrue(btbP < 0.0f && btbH < 0.0f, L"Enlarge must preserve BTB (< 0)");
				Assert::IsTrue(wtwP > 1.0f && wtwH > 1.0f, L"Enlarge must preserve WTW (> 1)");
			}

			// Multi-frame slow exact-pan sequence (3 frames, 0.5 source px/frame).
			for (int f = 0; f < 3; ++f)
			{
				int sx, sy, ex, ey;
				const std::vector<float> panData = MakeMultiZonePattern(sw, sh, false, 0.5 * f, 0.185 * f, sx, sy, ex, ey);
				ScopedTex panTex = CreateFloatTex(gpu, rgba32f, sw, sh, panData.data(), false);
				const std::vector<float> outPan = RenderScene(fixture, rgba32f, panTex, dw, dh,
					PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, false, nullptr, &pl_filter_ewa_lanczossharp,
					&mod, stNoMotion, static_cast<uint64_t>(20 + f), nullptr, &up, nullptr);
				AssertAllFinite(outPan, L"Kaiser8EnlargeHybrid slow-pan output must be finite");
			}

			// HDR/PQ linear-mode enlargement check (verifies TA_IS_LINEAR carry path + finite output + BTB/WTW).
			int hspX = 0, hspY = 0, hedX = 0, hedY = 0;
			const std::vector<float> hdrData = MakeMultiZonePattern(sw, sh, true, 0.0, 0.0, hspX, hspY, hedX, hedY);
			ScopedTex hdrSrc = CreateFloatTex(gpu, rgba32f, sw, sh, hdrData.data(), false);
			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Kaiser8EnlargeHybrid);
			const std::vector<float> hdrHyb = RenderScene(fixture, rgba32f, hdrSrc, dw, dh,
				PL_COLOR_TRC_PQ, PL_COLOR_PRIM_BT_2020, true, nullptr, &pl_filter_ewa_lanczossharp,
				&mod, stNoMotion, 30, nullptr, &up, nullptr);
			AssertAllFinite(hdrHyb, L"Kaiser8EnlargeHybrid HDR/PQ output must be finite");

			mod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Kaiser8EnlargePure);
			const std::vector<float> hdrPure = RenderScene(fixture, rgba32f, hdrSrc, dw, dh,
				PL_COLOR_TRC_PQ, PL_COLOR_PRIM_BT_2020, true, nullptr, &pl_filter_ewa_lanczossharp,
				&mod, stNoMotion, 31, nullptr, &up, nullptr);
			AssertAllFinite(hdrPure, L"Kaiser8EnlargePure HDR/PQ output must be finite");

			// Sharp Red-Team spec check: BTB/WTW carry on linear-mode enlargement vs lib.py:116 area-box carry.
			// Compare in normalized BT.2408 linear light (1.0 = 10000 nits) since dst is PQ-encoded.
			const std::vector<double> hdrCode = ExtractLuma(hdrData, sw, sh, true);
			std::vector<double> hdrClippedCode(hdrCode.size(), 0.0), hdrCarry(hdrCode.size(), 0.0);
			for (size_t i = 0; i < hdrCode.size(); ++i)
			{
				const double yLin = (hdrCode[i] < 0.0) ? hdrCode[i] : (hdrCode[i] > 1.0 ? hdrCode[i] : RefPqToLin(hdrCode[i]));
				const double c = (std::max)(0.0, (std::min)(1.0, yLin));
				hdrClippedCode[i] = RefLinToPq(c);
				hdrCarry[i] = yLin - c;
			}
			const std::vector<double> carryArea = RefOrtho2D(hdrCarry, sw, sh, dw, dh, RefKernelKind::Area, 0.5);
			const std::vector<double> k4Code = RefOrtho2D(hdrClippedCode, sw, sh, dw, dh, RefKernelKind::KaiserSinc, 4.0, 1.0, 0.95, 5.0, 0.5);
			double maxCarryStepDiff = 0.0;
			for (int y = dh / 2 + 12; y < dh - 12; ++y)
			{
				for (int x = dw / 2 + 2; x < dw - 2; ++x)
				{
					const size_t o = static_cast<size_t>(y) * dw + x;
					const double refLin = RefPqToLin(k4Code[o]) + carryArea[o];
					const double gotRaw = hdrPure[o * 4];
					const double gotLin = (gotRaw < 0.0) ? gotRaw : (gotRaw > 1.0 ? gotRaw : RefPqToLin(gotRaw));
					if (refLin >= 0.0 && refLin <= 1.0)
						maxCarryStepDiff = (std::max)(maxCarryStepDiff, std::fabs(gotLin - refLin));
				}
			}
			// Tolerance matches lib.py:116 area-carry spec (flags divergence if prod uses Kaiser8/CatmullRom on taSrcCarry).
			Assert::IsTrue(maxCarryStepDiff <= 2e-3,
				L"HDR/PQ enlarge BTB/WTW carry step must match lib.py:116 area-box carry (flags Kaiser8/CatmullRom carry divergence)");

			MaybeDumpDiagnostic("kaiser8_enlarge_pure_sdr", pureWithMotion, todayUp, dw, dh,
				(spX * dw) / sw, (spY * dh) / sh, (edX * dw) / sw, (edY * dh) / sh);
			MaybeDumpDiagnostic("kaiser8_enlarge_hybrid_sdr", hybridWithMotion, todayUp, dw, dh,
				(spX * dw) / sw, (spY * dh) / sh, (edX * dw) / sw, (edY * dh) / sh);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SetTestArmOffMatchesCleanModuleBitExact)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SetTestArmOffMatchesCleanModuleBitExact)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP device creation failed");
			pl_gpu gpu = fixture.Gpu();
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba32f);

			const std::string ssimSrc = LoadBundledShader("SSimDownscaler.glsl");
			ScopedUserHook ssim(pl_mpv_user_shader_parse(gpu, ssimSrc.data(), ssimSrc.size()));
			Assert::IsNotNull(ssim.hook);

			const int sw = 192, sh = 128, dw = 128, dh = 86;
			int spX = 0, spY = 0, edX = 0, edY = 0;
			const std::vector<float> sceneData = MakeMultiZonePattern(sw, sh, false, 0.0, 0.0, spX, spY, edX, edY);
			ScopedTex scene = CreateFloatTex(gpu, rgba32f, sw, sh, sceneData.data(), false);

			AdaptiveDownscale::Settings st;
			st.wBase = 0.2f;
			st.grainFloor = 1.0f;

			// Baseline: fresh module never touched by any test arm.
			AdaptiveDownscale::Module cleanMod;
			ScopedModule cleanGuard(cleanMod);
			const std::vector<float> cleanOut = RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, true, &pl_filter_mitchell, nullptr,
				&cleanMod, st, 1, ssim.hook, nullptr, nullptr);

			// Toggled module: FixedShrink -> Kaiser8EnlargeHybrid -> Off.
			AdaptiveDownscale::Module dirtyMod;
			ScopedModule dirtyGuard(dirtyMod);
			dirtyMod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::FixedShrink);
			(void)RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, true, &pl_filter_mitchell, nullptr,
				&dirtyMod, st, 1, ssim.hook, nullptr, nullptr);

			AdaptiveDownscale::Upscale up;
			up.on = true;
			up.wBase = 1.0f;
			up.nativeWidth = static_cast<float>(sw);
			up.nativeHeight = static_cast<float>(sh);
			dirtyMod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Kaiser8EnlargeHybrid);
			(void)RenderScene(fixture, rgba32f, scene, sw * 2, sh * 2,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, false, nullptr, &pl_filter_ewa_lanczossharp,
				&dirtyMod, st, 2, nullptr, &up, nullptr);

			dirtyMod.SetTestArmForTestBuild(AdaptiveDownscale::TestArm::Off);
			const std::vector<float> restoredOut = RenderScene(fixture, rgba32f, scene, dw, dh,
				PL_COLOR_TRC_SRGB, PL_COLOR_PRIM_BT_709, true, &pl_filter_mitchell, nullptr,
				&dirtyMod, st, 1, ssim.hook, nullptr, nullptr);

			Assert::AreEqual(cleanOut.size(), restoredOut.size());
			Assert::AreEqual(0, std::memcmp(cleanOut.data(), restoredOut.data(), cleanOut.size() * sizeof(float)),
				L"Toggling FixedShrink -> Kaiser8EnlargeHybrid -> Off must match fresh Module bit-exact");
		}
	};

	// =========================================================================
	// 3. Full-resolution timing & VRAM telemetry (Category: Bench)
	// =========================================================================
	TEST_CLASS(HybridScalerTestBuildBenchTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FixedShrinkFullResBenchAndVram)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FixedShrinkFullResBenchAndVram)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"FixedShrinkFullResBenchAndVram", HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"FixedShrinkFullResBenchAndVram", ExtendedRangeGpuProbe::OnHardwareGpu(), "VP_TEST_GPU=hardware required"))
				return;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			pl_gpu gpu = fixture.Gpu();
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba32f);
			const std::string ssimSrc = LoadBundledShader("SSimDownscaler.glsl");
			ScopedUserHook ssim(pl_mpv_user_shader_parse(gpu, ssimSrc.data(), ssimSrc.size()));
			Assert::IsNotNull(ssim.hook);

			struct SizeCase { int dw, dh; const char* name; };
			const SizeCase cases[] = {
				{ 2560, 1440, "4K->1440p" },
				{ 2560, 1600, "4K->1600p" },
				{ 1920, 1080, "4K->1080p" },
			};
			const int sw = 3840, sh = 2160;
			const std::string outDir = GetEnvString("VPV_SCALER_TEST_OUT_DIR");
			AdaptiveDownscale::Settings st;
			st.wBase = 0.2f;
			st.grainFloor = 1.0f;

			for (bool hdrPq : { false, true })
			{
				int spX = 0, spY = 0, edX = 0, edY = 0;
				const std::vector<float> srcData = MakeMultiZonePattern(sw, sh, hdrPq, 0.0, 0.0, spX, spY, edX, edY);
				ScopedTex src = CreateFloatTex(gpu, rgba32f, sw, sh, srcData.data(), false);
				for (const SizeCase& sc : cases)
				{
					for (AdaptiveDownscale::TestArm arm : { AdaptiveDownscale::TestArm::Off, AdaptiveDownscale::TestArm::FixedShrink })
					{
						AdaptiveDownscale::Module mod;
						ScopedModule modGuard(mod);
						mod.SetTestArmForTestBuild(arm);
						const double vramBefore = QueryLocalVramMb(fixture.Device());
						// Warmup
						(void)RenderScene(fixture, rgba32f, src, sc.dw, sc.dh,
							hdrPq ? PL_COLOR_TRC_PQ : PL_COLOR_TRC_SRGB,
							hdrPq ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709,
							true, &pl_filter_mitchell, nullptr, &mod, st, 1, ssim.hook, nullptr, nullptr);
						const double vramAfter = QueryLocalVramMb(fixture.Device());
						std::vector<double> times;
						for (int i = 0; i < 5; ++i)
						{
							const auto t0 = std::chrono::steady_clock::now();
							(void)RenderScene(fixture, rgba32f, src, sc.dw, sc.dh,
								hdrPq ? PL_COLOR_TRC_PQ : PL_COLOR_TRC_SRGB,
								hdrPq ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709,
								true, &pl_filter_mitchell, nullptr, &mod, st, static_cast<uint64_t>(2 + i), ssim.hook, nullptr, nullptr);
							const auto t1 = std::chrono::steady_clock::now();
							times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
						}
						std::sort(times.begin(), times.end());
						const double medianMs = times[times.size() / 2];
						const double p95Ms = times.back();
						// Analytical RGBA32F working-set estimate (no Module::TextureBytes() API exposed)
						const uint64_t estBytes = (arm == AdaptiveDownscale::TestArm::FixedShrink)
							? (3ull * sw * sh + 5ull * sc.dw * sc.dh + 1ull * sw * sc.dh) * 16ull
							: (1ull * sc.dw * sc.dh) * 16ull;
						std::ostringstream oss;
						oss.imbue(std::locale::classic());
						oss << sc.name << "," << (arm == AdaptiveDownscale::TestArm::Off ? "Today" : "FixedShrink")
							<< "," << (hdrPq ? "HDR_PQ" : "SDR") << ","
							<< std::fixed << std::setprecision(3) << medianMs << "," << p95Ms << ","
							<< (vramAfter - vramBefore) << "," << estBytes << ",0,0,0,0,0";
						Logger::WriteMessage((oss.str() + "\n").c_str());
						AppendMetricsCsv(outDir, oss.str());
					}
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Kaiser8EnlargeFullResBenchAndVram)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Kaiser8EnlargeFullResBenchAndVram)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"Kaiser8EnlargeFullResBenchAndVram", HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"Kaiser8EnlargeFullResBenchAndVram", ExtendedRangeGpuProbe::OnHardwareGpu(), "VP_TEST_GPU=hardware required"))
				return;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create());
			pl_gpu gpu = fixture.Gpu();
			pl_fmt rgba32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(rgba32f);

			struct SizeCase { int dw, dh; const char* name; };
			const SizeCase cases[] = {
				{ 2560, 1600, "1080p->1600p" },
				{ 3840, 2160, "1080p->4K" },
			};
			const int sw = 1920, sh = 1080;
			const std::string outDir = GetEnvString("VPV_SCALER_TEST_OUT_DIR");
			AdaptiveDownscale::Settings st;
			st.grainFloor = 1.0f;
			AdaptiveDownscale::Upscale up;
			up.on = true;
			up.wBase = 1.0f;
			up.nativeWidth = static_cast<float>(sw);
			up.nativeHeight = static_cast<float>(sh);

			for (bool hdrPq : { false, true })
			{
				int spX = 0, spY = 0, edX = 0, edY = 0;
				const std::vector<float> srcData = MakeMultiZonePattern(sw, sh, hdrPq, 0.0, 0.0, spX, spY, edX, edY);
				ScopedTex src = CreateFloatTex(gpu, rgba32f, sw, sh, srcData.data(), false);
				for (const SizeCase& sc : cases)
				{
					const AdaptiveDownscale::TestArm arms[] = {
						AdaptiveDownscale::TestArm::Off,
						AdaptiveDownscale::TestArm::Kaiser8EnlargeHybrid,
						AdaptiveDownscale::TestArm::Kaiser8EnlargePure,
					};
					for (AdaptiveDownscale::TestArm arm : arms)
					{
						const char* armName = (arm == AdaptiveDownscale::TestArm::Off) ? "Today"
							: (arm == AdaptiveDownscale::TestArm::Kaiser8EnlargeHybrid) ? "Kaiser8Hybrid" : "Kaiser8Pure";
						AdaptiveDownscale::Module mod;
						ScopedModule modGuard(mod);
						mod.SetTestArmForTestBuild(arm);
						const double vramBefore = QueryLocalVramMb(fixture.Device());
						(void)RenderScene(fixture, rgba32f, src, sc.dw, sc.dh,
							hdrPq ? PL_COLOR_TRC_PQ : PL_COLOR_TRC_SRGB,
							hdrPq ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709,
							hdrPq, nullptr, &pl_filter_ewa_lanczossharp, &mod, st, 1, nullptr, &up, nullptr);
						const double vramAfter = QueryLocalVramMb(fixture.Device());
						std::vector<double> times;
						for (int i = 0; i < 5; ++i)
						{
							const auto t0 = std::chrono::steady_clock::now();
							(void)RenderScene(fixture, rgba32f, src, sc.dw, sc.dh,
								hdrPq ? PL_COLOR_TRC_PQ : PL_COLOR_TRC_SRGB,
								hdrPq ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_BT_709,
								hdrPq, nullptr, &pl_filter_ewa_lanczossharp, &mod, st, static_cast<uint64_t>(2 + i), nullptr, &up, nullptr);
							const auto t1 = std::chrono::steady_clock::now();
							times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
						}
						std::sort(times.begin(), times.end());
						const double medianMs = times[times.size() / 2];
						const double p95Ms = times.back();
						const uint64_t estBytes = (arm == AdaptiveDownscale::TestArm::Off)
							? (1ull * sc.dw * sc.dh) * 16ull
							: ((arm == AdaptiveDownscale::TestArm::Kaiser8EnlargePure ? 1ull : 2ull) * sc.dw * sc.dh + 1ull * sw * sc.dh) * 16ull;
						std::ostringstream oss;
						oss.imbue(std::locale::classic());
						oss << sc.name << "," << armName << "," << (hdrPq ? "HDR_PQ" : "SDR") << ","
							<< std::fixed << std::setprecision(3) << medianMs << "," << p95Ms << ","
							<< (vramAfter - vramBefore) << "," << estBytes << ",0,0,0,0,0";
						Logger::WriteMessage((oss.str() + "\n").c_str());
						AppendMetricsCsv(outDir, oss.str());
					}
				}
			}
		}
	};
}
