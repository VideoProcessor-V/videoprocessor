// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR red tests (E1 / E3): the coded-picture fixtures of TextureRestoreTests.cpp (Scene, Dctq, grain, P010-style upload /
// download, the WARP device with the shared no-cut scene reader), shared by the new TextureRestore GPU test files so they do
// not depend on that file's translation unit. The bodies are the TextureRestoreTests.cpp ones (same law, same seeds).
#pragma once

#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/TextureRestoreModel.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace PRepairTexture
{
	using TextureRestoreModel::Image;
	constexpr double kCode8 = 4.0;   // one 8-bit code in 10-bit codes

	inline std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	inline Image Blur(const Image& a, double s)
	{
		const int r = (std::max)(1, static_cast<int>(std::ceil(3.0 * s)));
		std::vector<double> k(2 * r + 1);
		double sum = 0.0;
		for (int i = -r; i <= r; ++i)
			sum += k[i + r] = std::exp(-0.5 * i * i / (s * s));
		for (double& v : k)
			v /= sum;
		Image t(a.w, a.h), o(a.w, a.h);
		for (int y = 0; y < a.h; ++y)
			for (int x = 0; x < a.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i)
					acc += k[i + r] * a.get(x + i, y);
				t.at(x, y) = acc;
			}
		for (int y = 0; y < a.h; ++y)
			for (int x = 0; x < a.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i)
					acc += k[i + r] * t.get(x, y + i);
				o.at(x, y) = acc;
			}
		return o;
	}

	inline Image Noise(int w, int h, std::mt19937& rng)
	{
		std::normal_distribution<double> n(0.0, 1.0);
		Image g(w, h);
		for (double& v : g.v)
			v = n(rng);
		return g;
	}

	inline double Std(const Image& a, int margin)
	{
		double mean = 0.0, sq = 0.0;
		int n = 0;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x)
			{
				mean += a.at(x, y);
				++n;
			}
		mean /= n;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x)
				sq += (a.at(x, y) - mean) * (a.at(x, y) - mean);
		return std::sqrt(sq / n);
	}

	// The lag-1 (horizontal and vertical, averaged) autocorrelation of a around its mean over the interior.
	inline double Lag1(const Image& a, int margin)
	{
		double mean = 0.0;
		int n = 0;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x)
			{
				mean += a.at(x, y);
				++n;
			}
		mean /= n;
		double c0 = 0.0, cx = 0.0, cy = 0.0;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x)
			{
				const double d = a.at(x, y) - mean;
				c0 += d * d;
				cx += d * (a.at(x + 1, y) - mean);
				cy += d * (a.at(x, y + 1) - mean);
			}
		return 0.5 * (cx + cy) / (c0 + 1e-30);
	}

	inline Image Sum(const Image& a, const Image& b)
	{
		Image o(a.w, a.h);
		for (size_t i = 0; i < o.v.size(); ++i)
			o.v[i] = a.v[i] + b.v[i];
		return o;
	}

	inline Image Diff(const Image& a, const Image& b)
	{
		Image o(a.w, a.h);
		for (size_t i = 0; i < o.v.size(); ++i)
			o.v[i] = a.v[i] - b.v[i];
		return o;
	}

	inline Image Grain(int w, int h, double sigma, bool soft, std::mt19937& rng)
	{
		Image g = Noise(w, h, rng);
		if (soft)
			g = Blur(g, 0.7);
		const double s = Std(g, 0);
		for (double& v : g.v)
			v *= sigma / s;
		return g;
	}

	inline Image Scene(int w, int h, std::mt19937& rng, double textureRms = 14.0)
	{
		std::uniform_real_distribution<double> u(0.0, 1.0);
		Image d(w, h);
		const int discs = w * h / 500;
		for (int k = 0; k < discs; ++k)
		{
			const double cx = u(rng) * w, cy = u(rng) * h, r = 2.0 + 12.0 * u(rng), a = -60.0 + 120.0 * u(rng);
			for (int y = (std::max)(0, static_cast<int>(cy - r) - 1); y < (std::min)(h, static_cast<int>(cy + r) + 2); ++y)
				for (int x = (std::max)(0, static_cast<int>(cx - r) - 1); x < (std::min)(w, static_cast<int>(cx + r) + 2); ++x)
					if (std::hypot(x - cx, y - cy) < r)
						d.at(x, y) += a;
		}
		d = Blur(d, 0.6);
		Image m = Blur(Noise(w, h, rng), 12.0);
		std::vector<double> sorted = m.v;
		std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
		const double median = sorted[sorted.size() / 2];
		for (double& v : m.v)
			v = v > median ? 1.0 : 0.0;
		m = Blur(m, 2.0);
		Image t = Sum(Blur(Noise(w, h, rng), 0.8), Blur(Noise(w, h, rng), 2.0));
		const double s1 = Std(t, 0);
		Image out(w, h);
		for (size_t i = 0; i < out.v.size(); ++i)
			out.v[i] = 512.0 + d.v[i] + m.v[i] * t.v[i] * textureRms / s1;
		return out;
	}

	inline void Deblock(Image& im, double q)
	{
		const double tc = q / 4.0, beta = q;
		auto clip = [](double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); };
		auto edge = [&](double& p2, double& p1, double& p0, double& q0, double& q1, double& q2) {
			if (std::fabs(p2 - 2.0 * p1 + p0) + std::fabs(q2 - 2.0 * q1 + q0) >= beta)
				return;
			double d = (9.0 * (q0 - p0) - 3.0 * (q1 - p1)) / 16.0;
			if (std::fabs(d) >= 10.0 * tc)
				return;
			d = clip(d, -tc, tc);
			const double dp = clip(((p2 + p0) / 2.0 - p1 + d) / 2.0, -tc / 2.0, tc / 2.0);
			const double dq = clip(((q2 + q0) / 2.0 - q1 - d) / 2.0, -tc / 2.0, tc / 2.0);
			p0 += d;
			q0 -= d;
			p1 += dp;
			q1 += dq;
		};
		for (int x = 8; x + 3 <= im.w; x += 8)
			for (int y = 0; y < im.h; ++y)
				edge(im.at(x - 3, y), im.at(x - 2, y), im.at(x - 1, y), im.at(x, y), im.at(x + 1, y), im.at(x + 2, y));
		for (int y = 8; y + 3 <= im.h; y += 8)
			for (int x = 0; x < im.w; ++x)
				edge(im.at(x, y - 3), im.at(x, y - 2), im.at(x, y - 1), im.at(x, y), im.at(x, y + 1), im.at(x, y + 2));
	}

	inline Image Dctq(const Image& img, double q)
	{
		double c[8][8];
		for (int u = 0; u < 8; ++u)
			for (int x = 0; x < 8; ++x)
				c[u][x] = (u == 0 ? std::sqrt(1.0 / 8.0) : std::sqrt(2.0 / 8.0)) * std::cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0);
		Image out(img.w, img.h);
		for (int by = 0; by + 8 <= img.h; by += 8)
			for (int bx = 0; bx + 8 <= img.w; bx += 8)
			{
				double tmp[8][8], co[8][8];
				for (int v = 0; v < 8; ++v)
					for (int x = 0; x < 8; ++x)
					{
						double acc = 0.0;
						for (int y = 0; y < 8; ++y)
							acc += c[v][y] * img.at(bx + x, by + y);
						tmp[v][x] = acc;
					}
				for (int v = 0; v < 8; ++v)
					for (int u = 0; u < 8; ++u)
					{
						double acc = 0.0;
						for (int x = 0; x < 8; ++x)
							acc += c[u][x] * tmp[v][x];
						if (u != 0 || v != 0)
						{
							const double a = std::floor(std::fabs(acc) / q + 1.0 / 6.0) * q;
							acc = acc < 0 ? -a : a;
						}
						co[v][u] = acc;
					}
				for (int v = 0; v < 8; ++v)
					for (int x = 0; x < 8; ++x)
					{
						double acc = 0.0;
						for (int u = 0; u < 8; ++u)
							acc += c[u][x] * co[v][u];
						tmp[v][x] = acc;
					}
				for (int y = 0; y < 8; ++y)
					for (int x = 0; x < 8; ++x)
					{
						double acc = 0.0;
						for (int v = 0; v < 8; ++v)
							acc += c[v][y] * tmp[v][x];
						out.at(bx + x, by + y) = acc;
					}
			}
		Deblock(out, q);
		return out;
	}

	inline Image Quantised(const Image& y)
	{
		Image q(y.w, y.h);
		for (size_t i = 0; i < q.v.size(); ++i)
			q.v[i] = static_cast<double>((std::min)(1023L, (std::max)(0L, std::lround(y.v[i]))));
		return q;
	}

	inline bool NoCutReader(uint64_t, FrameAnalysis::Scene& scene)
	{
		scene = FrameAnalysis::Scene();
		return true;
	}

	inline TextureRestore::Params Frame(uint64_t sequence, double cap = TextureRestore::kDefaultCap)
	{
		TextureRestore::Params p;
		p.cap = cap;
		p.colorDepth = 10;
		p.sourceHz = 24.0;
		p.bitrateQuality = 1.0;
		p.sequence = sequence;
		p.sceneReader = &NoCutReader;
		return p;
	}

	struct GpuDevice
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_dispatch dispatch = nullptr;
		VpDetailRestore::SceneReaderFn prevSceneReader = nullptr;
		bool savedSceneReader = false;
		~GpuDevice()
		{
			if (savedSceneReader)
				VpDetailRestore::DefaultSceneReader() = prevSceneReader;
			if (dispatch)
				pl_dispatch_destroy(&dispatch);
			if (d3d11)
				::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (log)
				pl_log_destroy(&log);
		}
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			log = pl_log_create(PL_API_VER, &lp);
			std::string name;
			const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			Microsoft::VisualStudio::CppUnitTestFramework::Logger::WriteMessage(("P-REPAIR texture GPU tests on: " + name).c_str());
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &params));
			if (!d3d11)
				return false;
			dispatch = pl_dispatch_create(log, d3d11->gpu);
			prevSceneReader = VpDetailRestore::DefaultSceneReader();
			savedSceneReader = true;
			VpDetailRestore::DefaultSceneReader() = &NoCutReader;
			return dispatch != nullptr;
		}
		pl_gpu Gpu() const { return d3d11->gpu; }
	};

	// 10-bit codes in a 16-bit plane (P010-like: bit_shift 6).
	inline pl_tex UploadLuma(pl_gpu gpu, const Image& y)
	{
		std::vector<uint16_t> data(y.v.size());
		for (size_t i = 0; i < data.size(); ++i)
			data[i] = static_cast<uint16_t>((std::min)(1023L, (std::max)(0L, std::lround(y.v[i]))) << 6);
		pl_tex_params p{};
		p.w = y.w;
		p.h = y.h;
		p.format = pl_find_named_fmt(gpu, "r16");
		p.sampleable = true;
		p.blit_src = true;
		p.initial_data = data.data();
		return pl_tex_create(gpu, &p);
	}

	// Component 0 of any plane texture in 10-bit codes (UNORM16 / half / float storage).
	inline Image Download(pl_gpu gpu, pl_tex tex)
	{
		pl_tex_params rp{};
		rp.w = tex->params.w;
		rp.h = tex->params.h;
		rp.format = tex->params.format;
		rp.host_readable = true;
		rp.blit_dst = true;
		struct ScopedPlTex
		{
			pl_gpu g = nullptr;
			pl_tex t = nullptr;
			~ScopedPlTex() { if (g && t) pl_tex_destroy(g, &t); }
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
		};
		ScopedPlTex readable{ gpu, pl_tex_create(gpu, &rp) };
		Microsoft::VisualStudio::CppUnitTestFramework::Assert::IsNotNull(readable.t, L"PRepairTextureFixtures::Download readable copy");
		pl_tex_blit_params bp{};
		bp.src = tex;
		bp.dst = readable.t;
		pl_tex_blit(gpu, &bp);
		const pl_fmt fmt = tex->params.format;
		const int nc = fmt->num_components;
		Image out(rp.w, rp.h);
		pl_tex_transfer_params d{};
		d.tex = readable.t;
		if (fmt->type == PL_FMT_FLOAT && fmt->component_depth[0] == 32)
		{
			std::vector<float> raw(out.v.size() * nc);
			d.ptr = raw.data();
			Microsoft::VisualStudio::CppUnitTestFramework::Assert::IsTrue(
				pl_tex_download(gpu, &d), L"PRepairTextureFixtures::Download float32 pl_tex_download failed");
			for (size_t i = 0; i < out.v.size(); ++i)
				out.v[i] = raw[i * nc] * 65535.0 / 64.0;
		}
		else
		{
			Microsoft::VisualStudio::CppUnitTestFramework::Assert::IsTrue(fmt->type != PL_FMT_FLOAT, L"half-float planes are not expected here");
			std::vector<uint16_t> raw(out.v.size() * nc);
			d.ptr = raw.data();
			Microsoft::VisualStudio::CppUnitTestFramework::Assert::IsTrue(
				pl_tex_download(gpu, &d), L"PRepairTextureFixtures::Download unorm16 pl_tex_download failed");
			for (size_t i = 0; i < out.v.size(); ++i)
				out.v[i] = raw[i * nc] / 64.0;
		}
		return out;
	}

	inline pl_frame LumaFrame(pl_tex tex)
	{
		pl_frame f{};
		f.num_planes = 1;
		f.planes[0].texture = tex;
		f.planes[0].components = 1;
		f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		f.repr.sys = PL_COLOR_SYSTEM_BT_709;
		f.repr.levels = PL_COLOR_LEVELS_LIMITED;
		f.repr.bits.sample_depth = 16;
		f.repr.bits.color_depth = 10;
		f.repr.bits.bit_shift = 6;
		f.color = pl_color_space_bt709;
		return f;
	}

	// The worst |a - b| and the RMS of (a - b) over [margin, w - margin) x [margin, h - margin).
	inline void Compare(const Image& a, const Image& b, int margin, double& worst, double& rms)
	{
		worst = 0.0;
		double sq = 0.0;
		int n = 0;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x)
			{
				const double d = a.at(x, y) - b.at(x, y);
				worst = (std::max)(worst, std::fabs(d));
				sq += d * d;
				++n;
			}
		rms = std::sqrt(sq / (std::max)(n, 1));
	}
}
