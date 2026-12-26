#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/tests/support/TextureRestoreModel.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/GrainGainProjection.h>
#include <VP-V/tests/support/GrainVisibilityMeasure.h>

#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/core/lib/GeneralRateAssumed.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>

#include <VP-V/modules/control/skeleton/PlTexBackend.h>

#include <libplacebo/dispatch.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// texture_restore (docs/VP-detail-restore.md; algorithm and constants:
// src/VP-V/modules/repair/texture_restore/TextureRestore.h). CPU tests run the reference model
// (TextureRestoreModel.h, which mirrors the shader); TextureRestoreGpu* tests check the shader
// against it on a libplacebo device (WARP unless VP_TEST_GPU=hardware); TextureRestoreRealClip*
// runs the model on the x265 breathing clips (VP_TEST_REAL_FOOTAGE).
namespace TextureRestoreTestsNs
{
	using TextureRestoreModel::Image;
	using TextureRestoreModel::Field;
	using TextureRestoreModel::Model;
	using TextureRestoreModel::BandEnergy;
	using TextureRestoreModel::MeasureBands;

	constexpr int kW = 256, kH = 128;
	constexpr double kCode8 = 4.0;   // one 8-bit code in 10-bit codes

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }
	void Log(const char* text) { Logger::WriteMessage(text); }

	Image Blur(const Image& a, double s)
	{
		const int r = (std::max)(1, static_cast<int>(std::ceil(3.0 * s)));
		std::vector<double> k(2 * r + 1);
		double sum = 0.0;
		for (int i = -r; i <= r; ++i) sum += k[i + r] = std::exp(-0.5 * i * i / (s * s));
		for (double& v : k) v /= sum;
		Image t(a.w, a.h), o(a.w, a.h);
		for (int y = 0; y < a.h; ++y)
			for (int x = 0; x < a.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i) acc += k[i + r] * a.get(x + i, y);
				t.at(x, y) = acc;
			}
		for (int y = 0; y < a.h; ++y)
			for (int x = 0; x < a.w; ++x)
			{
				double acc = 0.0;
				for (int i = -r; i <= r; ++i) acc += k[i + r] * t.get(x, y + i);
				o.at(x, y) = acc;
			}
		return o;
	}

	Image Noise(int w, int h, std::mt19937& rng)
	{
		std::normal_distribution<double> n(0.0, 1.0);
		Image g(w, h);
		for (double& v : g.v) v = n(rng);
		return g;
	}

	double Std(const Image& a, int margin)
	{
		double mean = 0.0, sq = 0.0;
		int n = 0;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x) { mean += a.at(x, y); ++n; }
		mean /= n;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x) sq += (a.at(x, y) - mean) * (a.at(x, y) - mean);
		return std::sqrt(sq / n);
	}

	double Corr(const Image& a, const Image& b, int margin)
	{
		double ma = 0, mb = 0;
		int n = 0;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x) { ma += a.at(x, y); mb += b.at(x, y); ++n; }
		ma /= n; mb /= n;
		double sab = 0, saa = 0, sbb = 0;
		for (int y = margin; y < a.h - margin; ++y)
			for (int x = margin; x < a.w - margin; ++x)
			{
				const double da = a.at(x, y) - ma, db = b.at(x, y) - mb;
				sab += da * db; saa += da * da; sbb += db * db;
			}
		return sab / std::sqrt(saa * sbb + 1e-30);
	}

	Image Diff(const Image& a, const Image& b)
	{
		Image o(a.w, a.h);
		for (size_t i = 0; i < o.v.size(); ++i) o.v[i] = a.v[i] - b.v[i];
		return o;
	}

	Image Sum(const Image& a, const Image& b)
	{
		Image o(a.w, a.h);
		for (size_t i = 0; i < o.v.size(); ++i) o.v[i] = a.v[i] + b.v[i];
		return o;
	}

	// Film grain of RMS sigma (codes): white, or soft (a 0.7 px Gaussian), fresh per call.
	Image Grain(int w, int h, double sigma, bool soft, std::mt19937& rng)
	{
		Image g = Noise(w, h, rng);
		if (soft) g = Blur(g, 0.7);
		const double s = Std(g, 0);
		for (double& v : g.v) v *= sigma / s;
		return g;
	}

	// A natural, step-like picture (10-bit codes): sharp discs (edges) and patches of fine
	// texture. In focus its mid-band share F is about 0.37; defocused by 3 px 0.12, 3.5 px 0.11.
	Image Scene(int w, int h, std::mt19937& rng, double textureRms = 14.0)
	{
		std::uniform_real_distribution<double> u(0.0, 1.0);
		Image d(w, h);
		const int discs = w * h / 500;
		for (int k = 0; k < discs; ++k)
		{
			const double cx = u(rng) * w, cy = u(rng) * h, r = 2.0 + 12.0 * u(rng), a = -60.0 + 120.0 * u(rng);
			for (int y = (std::max)(0, static_cast<int>(cy - r) - 1); y < (std::min)(h, static_cast<int>(cy + r) + 2); ++y)
				for (int x = (std::max)(0, static_cast<int>(cx - r) - 1); x < (std::min)(w, static_cast<int>(cx + r) + 2); ++x)
					if (std::hypot(x - cx, y - cy) < r) d.at(x, y) += a;
		}
		d = Blur(d, 0.6);
		Image m = Blur(Noise(w, h, rng), 12.0);
		std::vector<double> sorted = m.v;
		std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
		const double median = sorted[sorted.size() / 2];
		for (double& v : m.v) v = v > median ? 1.0 : 0.0;
		m = Blur(m, 2.0);
		Image t = Sum(Blur(Noise(w, h, rng), 0.8), Blur(Noise(w, h, rng), 2.0));
		const double s1 = Std(t, 0);
		Image out(w, h);
		for (size_t i = 0; i < out.v.size(); ++i) out.v[i] = 512.0 + d.v[i] + m.v[i] * t.v[i] * textureRms / s1;
		return out;
	}

	// An HEVC-like weak deblocking filter across the 8x8 grid (x265's in-loop filter leaves no
	// block grid on the real clips): tc = q / 4, edges with local activity below q.
	void Deblock(Image& im, double q)
	{
		const double tc = q / 4.0, beta = q;
		auto clip = [](double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); };
		auto edge = [&](double& p2, double& p1, double& p0, double& q0, double& q1, double& q2) {
			if (std::fabs(p2 - 2.0 * p1 + p0) + std::fabs(q2 - 2.0 * q1 + q0) >= beta) return;
			double d = (9.0 * (q0 - p0) - 3.0 * (q1 - p1)) / 16.0;
			if (std::fabs(d) >= 10.0 * tc) return;
			d = clip(d, -tc, tc);
			const double dp = clip(((p2 + p0) / 2.0 - p1 + d) / 2.0, -tc / 2.0, tc / 2.0);
			const double dq = clip(((q2 + q0) / 2.0 - q1 - d) / 2.0, -tc / 2.0, tc / 2.0);
			p0 += d; q0 -= d; p1 += dp; q1 += dq;
		};
		for (int x = 8; x + 3 <= im.w; x += 8)
			for (int y = 0; y < im.h; ++y)
				edge(im.at(x - 3, y), im.at(x - 2, y), im.at(x - 1, y), im.at(x, y), im.at(x + 1, y), im.at(x + 2, y));
		for (int y = 8; y + 3 <= im.h; y += 8)
			for (int x = 0; x < im.w; ++x)
				edge(im.at(x, y - 3), im.at(x, y - 2), im.at(x, y - 1), im.at(x, y), im.at(x, y + 1), im.at(x, y + 2));
	}

	// 8x8 DCT quantisation (a codec's residual coding without prediction): every AC
	// coefficient to a step q with a dead zone (x265 inter rounding, 1/6), DC kept; then the
	// in-loop deblocking.
	Image Dctq(const Image& img, double q)
	{
		static double c[8][8];
		static bool init = false;
		if (!init)
		{
			for (int u = 0; u < 8; ++u)
				for (int x = 0; x < 8; ++x)
					c[u][x] = (u == 0 ? std::sqrt(1.0 / 8.0) : std::sqrt(2.0 / 8.0)) * std::cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0);
			init = true;
		}
		Image out(img.w, img.h);
		for (int by = 0; by + 8 <= img.h; by += 8)
			for (int bx = 0; bx + 8 <= img.w; bx += 8)
			{
				double tmp[8][8], co[8][8];
				for (int v = 0; v < 8; ++v)
					for (int x = 0; x < 8; ++x)
					{
						double acc = 0.0;
						for (int y = 0; y < 8; ++y) acc += c[v][y] * img.at(bx + x, by + y);
						tmp[v][x] = acc;
					}
				for (int v = 0; v < 8; ++v)
					for (int u = 0; u < 8; ++u)
					{
						double acc = 0.0;
						for (int x = 0; x < 8; ++x) acc += c[u][x] * tmp[v][x];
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
						for (int u = 0; u < 8; ++u) acc += c[u][x] * co[v][u];
						tmp[v][x] = acc;
					}
				for (int y = 0; y < 8; ++y)
					for (int x = 0; x < 8; ++x)
					{
						double acc = 0.0;
						for (int v = 0; v < 8; ++v) acc += c[v][y] * tmp[v][x];
						out.at(bx + x, by + y) = acc;
					}
			}
		Deblock(out, q);
		return out;
	}

	TextureRestore::Params Frame(uint64_t sequence, double cap = TextureRestore::kDefaultCap, double hz = 24.0)
	{
		TextureRestore::Params p;
		p.cap = cap;
		p.colorDepth = 10;
		p.sourceHz = hz;
		p.bitrateQuality = 1.0;
		p.sequence = sequence;
		return p;
	}

	double MaxAbsDiff(const Image& a, const Image& b)
	{
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i) m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
		return m;
	}

	// The mean square of (a - b) over a rectangle.
	double Mse(const Image& a, const Image& b, int x0, int y0, int x1, int y1)
	{
		double s = 0.0;
		int n = 0;
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x) { const double d = a.at(x, y) - b.at(x, y); s += d * d; ++n; }
		return s / (std::max)(n, 1);
	}

	// Tiles whose centre lies in [x0, x1) x [y0, y1).
	template <typename F>
	void ForTilesIn(const Model& m, int x0, int y0, int x1, int y1, F f)
	{
		const int T = m.Tile();
		for (int ty = 0; ty < m.TileH(); ++ty)
			for (int tx = 0; tx < m.TileW(); ++tx)
			{
				const double cx = (tx + 0.5) * T, cy = (ty + 0.5) * T;
				if (cx >= x0 && cx < x1 && cy >= y0 && cy < y1) f(m.Debug()[static_cast<size_t>(ty) * m.TileW() + tx]);
			}
	}

	// A stand-in for the de-judder's field (test infrastructure only: the module never matches):
	// a global translation from a quarter-resolution search, refined per 16x16 block by +-3 px;
	// a block is trusted when its match error is small. v = the content's motion prev -> cur.
	Field BlockField(const Image& prev, const Image& cur)
	{
		auto quarter = [](const Image& a) {
			Image q(a.w / 4, a.h / 4);
			for (int y = 0; y < q.h; ++y)
				for (int x = 0; x < q.w; ++x)
				{
					double s = 0.0;
					for (int j = 0; j < 4; ++j)
						for (int i = 0; i < 4; ++i) s += a.at(4 * x + i, 4 * y + j);
					q.at(x, y) = s / 16.0;
				}
			return q;
		};
		const Image qp = quarter(prev), qc = quarter(cur);
		int gx = 0, gy = 0;
		double best = 1e300;
		const int R = 10, m = 12;
		for (int dy = -R; dy <= R; ++dy)
			for (int dx = -R; dx <= R; ++dx)
			{
				double s = 0.0;
				for (int y = m; y < qc.h - m; ++y)
					for (int x = m; x < qc.w - m; ++x) s += std::fabs(qc.at(x, y) - qp.at(x + dx, y + dy));
				if (s < best) { best = s; gx = dx; gy = dy; }
			}
		Field f((cur.w + 15) / 16, (cur.h + 15) / 16, 0.0f, 0.0f, 0.0f);
		for (int by = 0; by < f.h; ++by)
			for (int bx = 0; bx < f.w; ++bx)
			{
				double bs = 1e300;
				int ox = 0, oy = 0;
				for (int dy = -3; dy <= 3; ++dy)
					for (int dx = -3; dx <= 3; ++dx)
					{
						const int sx = 4 * gx + dx, sy = 4 * gy + dy;
						double s = 0.0;
						for (int y = by * 16; y < (std::min)(cur.h, by * 16 + 16); ++y)
							for (int x = bx * 16; x < (std::min)(cur.w, bx * 16 + 16); ++x) s += std::fabs(cur.at(x, y) - prev.get(x + sx, y + sy));
						if (s < bs) { bs = s; ox = sx; oy = sy; }
					}
				float* v = f.at(bx, by);
				v[0] = static_cast<float>(-ox);
				v[1] = static_cast<float>(-oy);
				v[2] = bs / 256.0 < 6.0 ? 1.0f : 0.0f;
			}
		return f;
	}

	// A GOP: I every `gop` frames (step qI), B between (qB).
	bool IsI(int t, int gop) { return t % gop == 0; }
}

namespace TextureRestoreTestsNs
{
	TEST_CLASS(TextureRestoreTests)
	{
	public:
		TEST_METHOD(TextureRestoreKeepsSteadyGrain)
		{
			// A static picture with fresh grain every frame (no coding: every frame equally good):
			// grain RMS within +-5 % at every frame, no more frame-to-frame grain correlation than
			// the input; white and soft, 0.5-4 8-bit codes.
			for (bool soft : { false, true })
				for (double sigma8 : { 0.5, 1.0, 2.0, 4.0 })
				{
					std::mt19937 rng(11u + static_cast<unsigned>(sigma8 * 8) + (soft ? 100u : 0u));
					const Image base = Scene(kW, kH, rng);
					Model model;
					Image prevIn, prevOut;
					double worst = 0.0, corrIn = 0.0, corrOut = 0.0;
					int n = 0;
					for (int t = 0; t < 24; ++t)
					{
						const Image g = Grain(kW, kH, sigma8 * kCode8, soft, rng);
						const Image in = Sum(base, g);
						const Image out = model.Frame(in, Frame(100 + t));
						const Image gin = Diff(in, base), gout = Diff(out, base);
						const double ratio = Std(gout, 16) / Std(gin, 16);
						worst = (std::max)(worst, std::fabs(ratio - 1.0));
						if (t > 0)
						{
							corrIn += Corr(gin, prevIn, 16);
							corrOut += Corr(gout, prevOut, 16);
							++n;
						}
						prevIn = gin;
						prevOut = gout;
					}
					corrIn /= n; corrOut /= n;
					char text[200];
					snprintf(text, sizeof(text), "steady %s grain %.1f: worst RMS change %.4f, tcorr in %.4f out %.4f", soft ? "soft" : "white", sigma8, worst, corrIn, corrOut);
					Log(text);
					Assert::IsTrue(worst <= 0.05, Wide(text).c_str());
					Assert::IsTrue(corrOut <= corrIn + 0.01, Wide(text).c_str());
				}
		}

		TEST_METHOD(TextureRestoreSynthesisesNoGrain)
		{
			// The reference frame is grainy, the next frames have none (a flat picture): nothing
			// is added - the stage only scales detail the frame has (output == input exactly).
			// And a textured frame whose grain the coder removed gets no grain-like energy in its
			// flat parts.
			std::mt19937 rng(5u);
			Image flat(kW, kH, 400.0);
			Model model;
			model.Frame(Sum(flat, Grain(kW, kH, 8.0 * kCode8, false, rng)), Frame(1));
			for (int t = 1; t < 6; ++t)
			{
				const Image out = model.Frame(flat, Frame(1 + t));
				Assert::AreEqual(0.0, MaxAbsDiff(out, flat), L"a frame without grain gets none");
			}
			// Coded: the I-frame keeps grain, the B-frames lose it; a flat patch stays flat.
			Image picture = Scene(kW, kH, rng);
			for (int y = 32; y < 96; ++y)
				for (int x = 128; x < 224; ++x) picture.at(x, y) = 500.0;
			Model coded;
			double worstAdded = 0.0;
			for (int t = 0; t < 8; ++t)
			{
				// The coder kept the grain on the I-frame and removed it from the B-frames.
				const Image in = t == 0 ? Dctq(Sum(picture, Grain(kW, kH, 3.0 * kCode8, false, rng)), 2.0) : Dctq(picture, 40.0);
				const Image out = coded.Frame(in, Frame(10 + t));
				if (t > 0) worstAdded = (std::max)(worstAdded, Mse(out, in, 152, 48, 200, 80));
			}
			char text[160];
			snprintf(text, sizeof(text), "flat patch after the coder removed the grain: added energy %.6f codes^2", worstAdded);
			Log(text);
			Assert::IsTrue(worstAdded <= 1e-12, Wide(text).c_str());
		}

		TEST_METHOD(TextureRestoreAddsNoTextureWhereDefocused)
		{
			// (a) The right half defocused (3.5 px) in every frame, GOP coded: its tiles get texture
			// gain 1 exactly; added energy no more than the grain equalisation of its own grain
			// allows ((cap^2 - 1) x its fine band). The left half (in focus) is restored.
			for (double sigma8 : { 0.0, 2.0 })
			{
				std::mt19937 rng(21u + static_cast<unsigned>(sigma8));
				const Image sharp = Scene(kW, kH, rng);
				const Image soft = Blur(sharp, 3.5);
				Image base = sharp;
				for (int y = 0; y < kH; ++y)
					for (int x = kW / 2; x < kW; ++x) base.at(x, y) = soft.at(x, y);
				Model model;
				double maxGainT = 1.0, added = 0.0, allowed = 0.0, leftGain = 1.0;
				for (int t = 0; t < 16; ++t)
				{
					const Image in = Dctq(Sum(base, Grain(kW, kH, sigma8 * kCode8, true, rng)), IsI(t, 8) ? 4.0 : 24.0);
					const Image out = model.Frame(in, Frame(30 + t));
					ForTilesIn(model, kW / 2 + 32, 0, kW, kH, [&](const TextureRestoreModel::TileDebug& d) { maxGainT = (std::max)(maxGainT, (std::max)(d.gT1, d.gT2)); });
					ForTilesIn(model, 16, 16, kW / 2 - 32, kH - 16, [&](const TextureRestoreModel::TileDebug& d) { leftGain = (std::max)(leftGain, d.gT1); });
					if (!IsI(t, 8))
					{
						added = (std::max)(added, Mse(out, in, kW / 2 + 40, 8, kW - 8, kH - 8));
						const BandEnergy e = MeasureBands(in, kW / 2 + 40, 8, kW - 8, kH - 8);
						allowed = (std::max)(allowed, (1.5 * 1.5 - 1.0) * e.e1);
					}
				}
				char text[200];
				snprintf(text, sizeof(text), "defocused half, grain %.1f: max texture gain %.6f, added %.5f codes^2 (grain equalisation bound %.5f); in-focus half gain %.3f",
					sigma8, maxGainT, added, allowed, leftGain);
				Log(text);
				Assert::IsTrue(maxGainT <= 1.0 + 1e-9, Wide(text).c_str());
				if (sigma8 == 0.0) Assert::AreEqual(1.0, maxGainT, Wide(text).c_str());
				if (sigma8 == 0.0) Assert::IsTrue(added <= 1e-3, Wide(text).c_str());
				Assert::IsTrue(added <= allowed + 1e-3, Wide(text).c_str());
				Assert::IsTrue(leftGain > 1.05, (L"the in-focus half is restored: " + Wide(text)).c_str());
			}
			// (b) A focus pull: frames 0-7 sharp (I at 0), from frame 8 the right half defocused
			// by 3 px (B-frames): no texture gain there, no texture energy added.
			for (double sigma8 : { 0.0, 2.0 })
			{
				std::mt19937 rng(41u + static_cast<unsigned>(sigma8));
				const Image sharp = Scene(kW, kH, rng);
				const Image soft = Blur(sharp, 3.0);
				Model model;
				double maxGainT = 1.0, added = 0.0, allowed = 0.0;
				for (int t = 0; t < 14; ++t)
				{
					Image base = sharp;
					if (t >= 8)
						for (int y = 0; y < kH; ++y)
							for (int x = kW / 2; x < kW; ++x) base.at(x, y) = soft.at(x, y);
					const Image in = Dctq(Sum(base, Grain(kW, kH, sigma8 * kCode8, true, rng)), t == 0 ? 4.0 : 24.0);
					const Image out = model.Frame(in, Frame(60 + t));
					if (t >= 8)
					{
						ForTilesIn(model, kW / 2 + 32, 0, kW, kH, [&](const TextureRestoreModel::TileDebug& d) { maxGainT = (std::max)(maxGainT, (std::max)(d.gT1, d.gT2)); });
						added = (std::max)(added, Mse(out, in, kW / 2 + 40, 8, kW - 8, kH - 8));
						const BandEnergy e = MeasureBands(in, kW / 2 + 40, 8, kW - 8, kH - 8);
						allowed = (std::max)(allowed, (1.5 * 1.5 - 1.0) * e.e1);
					}
				}
				char text[200];
				snprintf(text, sizeof(text), "focus pull, grain %.1f: max texture gain %.6f, added %.5f codes^2 (grain equalisation bound %.5f)", sigma8, maxGainT, added, allowed);
				Log(text);
				Assert::IsTrue(maxGainT <= 1.0 + 1e-9, Wide(text).c_str());
				if (sigma8 == 0.0) Assert::AreEqual(1.0, maxGainT, Wide(text).c_str());
				if (sigma8 == 0.0) Assert::IsTrue(added <= 1e-3, Wide(text).c_str());
				Assert::IsTrue(added <= allowed + 1e-3, Wide(text).c_str());
			}
		}

		TEST_METHOD(TextureRestoreRestoresCodedTexture)
		{
			// A static textured picture, fresh grain per frame, GOP 8 (I finely coded, B coarsely):
			// on B-frames the fine and mid bands move towards the original's and never above the
			// best-coded (I) frame's; I-frames unchanged (band gain 1.00 +- 0.01).
			for (int variant = 0; variant < 3; ++variant)
			{
				const double sigma8 = variant == 0 ? 0.0 : (variant == 1 ? 0.75 : 1.5);
				const bool softGrain = variant == 2;
				std::mt19937 rng(71u + variant);
				const Image base = Scene(kW, kH, rng);
				Model model;
				BandEnergy lastI;
				double towards1 = 0.0, towards2 = 0.0, overI = 0.0, iGain = 0.0, mseIn = 0.0, mseOut = 0.0;
				bool closerToOrig = true;
				int nb = 0;
				for (int t = 0; t < 24; ++t)
				{
					const Image orig = Sum(base, Grain(kW, kH, sigma8 * kCode8, softGrain, rng));
					const Image in = Dctq(orig, IsI(t, 8) ? 4.0 : 24.0);
					const Image out = model.Frame(in, Frame(200 + t));
					const BandEnergy eo = MeasureBands(orig, 16, 16, kW - 16, kH - 16);
					const BandEnergy ei = MeasureBands(in, 16, 16, kW - 16, kH - 16);
					const BandEnergy eu = MeasureBands(out, 16, 16, kW - 16, kH - 16);
					if (IsI(t, 8))
					{
						lastI = ei;
						iGain = (std::max)(iGain, std::fabs(std::sqrt(eu.e1 / ei.e1) - 1.0));
						iGain = (std::max)(iGain, std::fabs(std::sqrt(eu.e2 / ei.e2) - 1.0));
						continue;
					}
					// The share of the gap to the best-coded (I) frame's level closed; the original is
					// further up (its lost grain cannot come back: nothing is synthesised).
					towards1 += (eu.e1 - ei.e1) / (lastI.e1 - ei.e1);
					towards2 += (eu.e2 - ei.e2) / (lastI.e2 - ei.e2);
					closerToOrig = closerToOrig && std::fabs(eu.e1 - eo.e1) <= std::fabs(ei.e1 - eo.e1) && std::fabs(eu.e2 - eo.e2) <= std::fabs(ei.e2 - eo.e2);
					overI = (std::max)(overI, (std::max)(eu.e1 / lastI.e1, eu.e2 / lastI.e2));
					mseIn += Mse(in, orig, 16, 16, kW - 16, kH - 16);
					mseOut += Mse(out, orig, 16, 16, kW - 16, kH - 16);
					++nb;
				}
				towards1 /= nb; towards2 /= nb;
				char text[240];
				snprintf(text, sizeof(text), "coded texture, %s grain %.2f: B gap to the I level closed fine %.3f mid %.3f; closer to the original %d; max over the I level %.3f; I-frame band gain |g-1| %.4f; B MSE %.2f -> %.2f",
					softGrain ? "soft" : "white", sigma8, towards1, towards2, closerToOrig ? 1 : 0, overI, iGain, mseIn / nb, mseOut / nb);
				Log(text);
				// With grain the I level includes grain the B-frames lost (it cannot come back).
				Assert::IsTrue(towards1 > (sigma8 > 0.0 ? 0.1 : 0.3) && towards1 <= 1.0, Wide(text).c_str());
				Assert::IsTrue(towards2 > 0.15 && towards2 <= 1.0, Wide(text).c_str());
				Assert::IsTrue(closerToOrig, Wide(text).c_str());
				Assert::IsTrue(overI <= 1.0, Wide(text).c_str());
				Assert::IsTrue(iGain <= 0.01, Wide(text).c_str());
			}
		}

		// Audit CRITICAL #1 + MEDIUM #11 regression & negative control: white grain (sigma = 3 codes) over strong
		// mid-band structure (E2 ~ 100 codes^2) must keep BOTH fine-band sN1 AND mid-band sN2 within +-5% of true
		// white-noise D1^2 / D2^2, preserve mid-band texture T2 and active focus/significance gate w > 0.5, and
		// remain continuous across f2 == whiteW2 (zero step discontinuity).
		TEST_METHOD(WhiteGrainOverStrongMidBandStructurePreservesFineGrainFloor)
		{
			constexpr double kPi = 3.14159265358979323846;
			std::mt19937 rng(777u);
			const Image white3 = Grain(kW, kH, 3.0, false, rng);
			Image whitePlane(kW, kH, 512.0);
			whitePlane = Sum(whitePlane, white3);
			const BandEnergy trueWhite = MeasureBands(whitePlane, 16, 16, kW - 16, kH - 16);

			// Construct mid-band sine structure (wavelength 12 px) scaled to exact E2 = 100 codes^2.
			Image structRaw(kW, kH, 0.0);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
					structRaw.at(x, y) = std::sin(2.0 * kPi * x / 12.0) * std::cos(2.0 * kPi * y / 12.0);
			const BandEnergy sRaw = MeasureBands(structRaw, 16, 16, kW - 16, kH - 16);
			const double amp = std::sqrt(100.0 / (std::max)(sRaw.e2, 1e-12));

			// Exact discrete Parseval shares + true D^2 of white3.
			float n1F = 0.0f, n2F = 0.0f, rhoF = 0.0f;
			TextureRestore::BandWhiteShares(1.0, n1F, n2F, rhoF);
			const double n1Share = static_cast<double>(n1F), n2Share = static_cast<double>(n2F);
			const double whiteSum = n1Share + n2Share, rhoW = static_cast<double>(rhoF);
			const double whiteW2 = n2Share / whiteSum;
			const double eight = TextureRestore::EightBitStep(10);
			const double ft = std::pow(TextureRestore::kTextureFloorCodes8 * eight, 2.0);
			const double sigFloor = std::pow(TextureRestore::CodingNoiseCodes8(1.0) * eight, 2.0);
			Assert::IsTrue(n1Share > 0.7 && n1Share < 0.85 && n2Share > 0.04 && n2Share < 0.07 && rhoW > 0.3 && rhoW < 0.5,
				L"exact discrete Parseval shares and white cross-band correlation in physical range");

			// Continuity at f2 == whiteW2 on pure white grain: zero step discontinuity in sN1, sN2, or g2Local.
			{
				const double n0 = 10.0;
				const double qPure = n0 * whiteSum;
				const double f2Lo = whiteW2 - 1e-6, f2Hi = whiteW2 + 1e-6;
				double aN1 = n0 * n1Share, aN2 = n0 * n2Share, aG2 = n0 * n2Share;
				double bN1 = n0 * n1Share, bN2 = n0 * n2Share, bG2 = n0 * n2Share;
				TextureRestoreModel::AdaptSoftGrain(qPure, qPure * (1.0 - f2Lo), qPure * f2Lo, aN1, aN2, whiteSum, whiteW2, rhoW, sigFloor, aN1, aN2, aG2);
				TextureRestoreModel::AdaptSoftGrain(qPure, qPure * (1.0 - f2Hi), qPure * f2Hi, bN1, bN2, whiteSum, whiteW2, rhoW, sigFloor, bN1, bN2, bG2);
				const double jump1 = std::fabs(bN1 - aN1) / aN1;
				const double jump2 = std::fabs(bN2 - aN2) / aN2;
				const double jumpG2 = std::fabs(bG2 - aG2) / aG2;
				Assert::IsTrue(jump1 < 1e-3 && jump2 < 1e-3 && jumpG2 < 1e-3,
					L"AdaptSoftGrain must be continuous across f2 == whiteW2 (no ~2x step discontinuity)");
			}

			// Measure tile energies on full-frame strong mid-band structure + white grain sigma = 3.
			Image structured(kW, kH, 512.0);
			for (size_t i = 0; i < structured.v.size(); ++i)
				structured.v[i] += structRaw.v[i] * amp + white3.v[i];
			const BandEnergy eStruct = MeasureBands(structured, 16, 16, kW - 16, kH - 16);
			Assert::IsTrue(eStruct.e2 > 90.0 && eStruct.e2 < 115.0, L"structured fixture has E2 ~ 100 codes^2");

			// Exact white-grain total D^2 = E[(D1+D2)^2] = (E[D1^2] + E[D2^2]) / whiteSum.
			const double trueN = (trueWhite.e1 + trueWhite.e2) / whiteSum;
			const double gtX = trueN * n1Share, gtY = trueN * n2Share;
			const double qBest = eStruct.e1 + eStruct.e2;
			double sN1 = gtX, sN2 = gtY, g2Local = gtY;
			TextureRestoreModel::AdaptSoftGrain(qBest, eStruct.e1, eStruct.e2, gtX, gtY, whiteSum, whiteW2, rhoW, sigFloor, sN1, sN2, g2Local);
			const double relErr1 = std::fabs(sN1 - trueWhite.e1) / trueWhite.e1;
			const double relErr2 = std::fabs(sN2 - trueWhite.e2) / trueWhite.e2;
			const double T2 = (std::max)(0.0, eStruct.e2 - TextureRestore::kGrainExcess * sN2);
			const double F = T2 / (T2 + eStruct.e3 + ft);
			const double focusW = RampMath::Smoothstep<double>(TextureRestore::kFocusLo, TextureRestore::kFocusHi, F, RampMath::SmoothRule::Unguarded);
			const double sigW = RampMath::Smoothstep<double>(TextureRestore::kTextureSigLo, TextureRestore::kTextureSigHi, T2 / (sN2 + sigFloor), RampMath::SmoothRule::Unguarded);
			const double wAct = focusW * focusW * sigW * sigW;
			char msg[320];
			snprintf(msg, sizeof(msg), "white sigma=3 over E2=%.1f: sN1=%.4f vs %.4f (err %.2f%%), sN2=%.4f vs %.4f (err %.2f%%), T2=%.2f, w=%.4f",
				eStruct.e2, sN1, trueWhite.e1, 100.0 * relErr1, sN2, trueWhite.e2, 100.0 * relErr2, T2, wAct);
			Log(msg);
			Assert::IsTrue(relErr1 <= 0.05, Wide(std::string("guarded Parseval law keeps sN1 within +-5%: ") + msg).c_str());
			Assert::IsTrue(relErr2 <= 0.05, Wide(std::string("guarded Parseval law keeps sN2 within +-5%: ") + msg).c_str());
			Assert::IsTrue(T2 >= 0.90 * eStruct.e2, Wide(std::string("preserved mid-band texture T2 not crushed by inflated sN2: ") + msg).c_str());
			Assert::IsTrue(wAct > 0.5, Wide(std::string("active focus/significance gate w > 0.5 on white grain over mid-band texture: ") + msg).c_str());

			// MODEL SELF-CHECKS (P6-TR-TESTS, S03 N8 remainder; these are NOT negative controls). The formulas below are hand-written
			// ungated variants of the soft-grain transfer, evaluated in this test only. They never run production code, so they
			// cannot fail on a production defect: they only show that this fixture separates the guarded law from the ungated one.
			// The production grain claims on GPU output are P-TD E4's (ptd-spec.md E4) and prepair-spec R-E1-d.
			// (a) an ungated fine-band transfer would crush sN1 far below the true white D1^2;
			// (b) an ungated sN2 = sNTotal * CAL2_RATIO * f2 would inflate sN2 > 15x, crushing T2 and w via T2/(sN2+sigFloor) < SIG_LO.
			const double f1 = eStruct.e1 / qBest, f2 = eStruct.e2 / qBest;
			const double unguardedSN1 = (std::min)(gtX, (trueN / (1.0 + 2.0 * rhoW * std::sqrt(f1 * f2))) * f1);
			const double unguardedErr1 = std::fabs(unguardedSN1 - trueWhite.e1) / trueWhite.e1;
			Assert::IsTrue(unguardedErr1 > 0.50,
				L"model self-check (test formula, not production): an ungated transfer would crush white-grain sN1 by >50% at E2=100");
			const double cal2Ratio = TextureRestore::kGrainCal2 / TextureRestore::kGrainCal1;
			const double unguardedSN2 = (std::max)(gtY, trueN * cal2Ratio * f2);
			const double unguardedT2 = (std::max)(0.0, eStruct.e2 - TextureRestore::kGrainExcess * unguardedSN2);
			Assert::IsTrue(unguardedSN2 > 15.0 * trueWhite.e2 && unguardedT2 < 0.88 * eStruct.e2,
				L"model self-check (test formula, not production): an ungated CAL2_RATIO*f2 would inflate sN2 >15x and crush T2 at E2=100");
			// At moderate mid-band texture E2 = 30 codes^2, ungated sN2 inflation drives T2/(sN2+sigFloor) < SIG_LO (killing w -> 0),
			// while guarded AdaptSoftGrain keeps BOTH sN1 and sN2 within +-5% and w > 0.5. The ungated branch below is again a
			// MODEL SELF-CHECK on a test-side formula, not a production negative control.
			{
				const double amp30 = std::sqrt(30.0 / (std::max)(sRaw.e2, 1e-12));
				Image modStruct(kW, kH, 512.0);
				for (size_t i = 0; i < modStruct.v.size(); ++i)
					modStruct.v[i] += structRaw.v[i] * amp30 + white3.v[i];
				const BandEnergy e30 = MeasureBands(modStruct, 16, 16, kW - 16, kH - 16);
				const double q30 = e30.e1 + e30.e2;
				double n1_30 = gtX, n2_30 = gtY, g2_30 = gtY;
				TextureRestoreModel::AdaptSoftGrain(q30, e30.e1, e30.e2, gtX, gtY, whiteSum, whiteW2, rhoW, sigFloor, n1_30, n2_30, g2_30);
				const double t2_30 = (std::max)(0.0, e30.e2 - TextureRestore::kGrainExcess * n2_30);
				const double f_30 = t2_30 / (t2_30 + e30.e3 + ft);
				const double fw30 = RampMath::Smoothstep<double>(TextureRestore::kFocusLo, TextureRestore::kFocusHi, f_30, RampMath::SmoothRule::Unguarded);
				const double sw30 = RampMath::Smoothstep<double>(TextureRestore::kTextureSigLo, TextureRestore::kTextureSigHi, t2_30 / (n2_30 + sigFloor), RampMath::SmoothRule::Unguarded);
				Assert::IsTrue(std::fabs(n1_30 - trueWhite.e1) / trueWhite.e1 <= 0.05 && std::fabs(n2_30 - trueWhite.e2) / trueWhite.e2 <= 0.05 && fw30 * fw30 * sw30 * sw30 > 0.5,
					L"guarded AdaptSoftGrain preserves sN1/sN2 within +-5% and w > 0.5 at E2=30");
				const double badN2_30 = (std::max)(gtY, trueN * cal2Ratio * (e30.e2 / q30));
				const double badT2_30 = (std::max)(0.0, e30.e2 - TextureRestore::kGrainExcess * badN2_30);
				const double badSigW30 = RampMath::Smoothstep<double>(TextureRestore::kTextureSigLo, TextureRestore::kTextureSigHi, badT2_30 / (badN2_30 + sigFloor), RampMath::SmoothRule::Unguarded);
				Assert::IsTrue(badSigW30 < 0.05,
					L"model self-check (test formula, not production): an ungated CAL2_RATIO*f2 would kill the significance gate at E2=30");
			}

			// End-to-end Model check on split frame (left flat + white3, right E2=100 + white3):
			// BOTH sN1 and sN2 stay faithful, T2 is preserved, and w > 0.5 across the structured RHS.
			Image splitFrame(kW, kH, 512.0);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
					splitFrame.at(x, y) += (x >= kW / 2 ? structRaw.at(x, y) * amp : 0.0) + white3.at(x, y);
			Model model;
			model.Frame(splitFrame, Frame(501));
			double rhsN1Min = 1e9, rhsN2Max = 0.0, rhsT2Min = 1e9, rhsWMin = 1e9;
			ForTilesIn(model, kW / 2 + 32, 16, kW - 16, kH - 16, [&](const TextureRestoreModel::TileDebug& d) {
				rhsN1Min = (std::min)(rhsN1Min, d.n1);
				rhsN2Max = (std::max)(rhsN2Max, d.n2);
				rhsT2Min = (std::min)(rhsT2Min, d.T2);
				rhsWMin = (std::min)(rhsWMin, d.w);
			});
			Assert::IsTrue(rhsN1Min >= 0.85 * trueWhite.e1,
				L"end-to-end Model preserves fine-band grain floor on structured half (never crushed)");
			Assert::IsTrue(rhsN2Max <= 1.50 * trueWhite.e2,
				L"end-to-end Model preserves mid-band grain floor on structured half (never inflated 12-29x)");
			Assert::IsTrue(rhsT2Min >= 80.0,
				L"end-to-end Model preserves mid-band texture T2 on structured half");
			Assert::IsTrue(rhsWMin > 0.5,
				L"end-to-end Model keeps focus/significance gate w > 0.5 on structured half");
		}

		TEST_METHOD(TextureRestoreFollowsVectorsOrStaysStill)
		{
			// The left half static, the right half panning 3 px per frame (GOP coded).
			// Without vectors: static tiles restore, moving ones do not (their references restart
			// where the low band moved). With a trusted field the moving half restores along the
			// vectors; an untrusted field restarts every block (output == input).
			std::mt19937 rng(91u);
			const Image big = Scene(kW + 64, kH, rng);
			auto frameAt = [&](int t) {
				Image f(kW, kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
						f.at(x, y) = x < kW / 2 ? big.at(x, y) : big.at((std::min)(kW + 63, x + 60 - 3 * t), y);
				return f;
			};
			const int fw = (kW + 15) / 16, fh = (kH + 15) / 16;
			Field moving(fw, fh, 0.0f, 0.0f, 1.0f);
			for (int y = 0; y < fh; ++y)
				for (int x = fw / 2; x < fw; ++x) moving.at(x, y)[0] = 3.0f;   // the content moves right by 3 px a frame
			const Field untrusted(fw, fh, 0.0f, 0.0f, 0.0f);
			for (int mode = 0; mode < 3; ++mode)
			{
				Model model;
				double staticGain = 0.0, movingGain = 0.0, movingDiff = 0.0;
				int nb = 0;
				for (int t = 0; t < 8; ++t)
				{
					const Image in = Dctq(frameAt(t), t == 0 ? 4.0 : 24.0);
					const Image out = model.Frame(in, Frame(300 + t), mode == 1 ? &moving : (mode == 2 ? &untrusted : nullptr));
					if (t == 0) continue;
					const BandEnergy si = MeasureBands(in, 16, 16, kW / 2 - 24, kH - 16), so = MeasureBands(out, 16, 16, kW / 2 - 24, kH - 16);
					const BandEnergy mi = MeasureBands(in, kW / 2 + 24, 16, kW - 16, kH - 16), mo = MeasureBands(out, kW / 2 + 24, 16, kW - 16, kH - 16);
					staticGain += so.e1 / si.e1;
					movingGain += mo.e1 / mi.e1;
					for (int y = 0; y < kH; ++y)
						for (int x = kW / 2 + 24; x < kW; ++x) movingDiff = (std::max)(movingDiff, std::fabs(out.at(x, y) - in.at(x, y)));
					if (mode == 2) Assert::AreEqual(0.0, MaxAbsDiff(out, in), L"untrusted blocks restart: output == input");
					++nb;
				}
				staticGain /= nb; movingGain /= nb;
				char text[200];
				snprintf(text, sizeof(text), "%s: static half fine-band energy x%.3f, moving half x%.3f (max change %.4f codes)",
					mode == 0 ? "no vectors" : (mode == 1 ? "trusted vectors" : "untrusted field"), staticGain, movingGain, movingDiff);
				Log(text);
				if (mode == 0)
				{
					Assert::IsTrue(staticGain > 1.1, Wide(text).c_str());
					Assert::IsTrue(movingGain < 1.03, (L"moving content without vectors is not restored: " + Wide(text)).c_str());
				}
				else if (mode == 1)
				{
					Assert::IsTrue(staticGain > 1.1, Wide(text).c_str());
					Assert::IsTrue(movingGain > 1.1, Wide(text).c_str());
				}
			}
		}

		TEST_METHOD(TextureRestoreRestartsAtDiscontinuities)
		{
			std::mt19937 rng(101u);
			const Image a = Scene(kW, kH, rng), b = Scene(kW, kH, rng);
			auto coded = [&](const Image& x, bool i) { return Dctq(x, i ? 4.0 : 24.0); };
			// Cut: the reference of A never reaches B.
			{
				Model model;
				model.Frame(coded(a, true), Frame(1));
				model.Frame(coded(a, false), Frame(2));
				const Image in = coded(b, false);
				const Image out = model.Frame(in, Frame(3));
				Assert::IsTrue(model.LastWasCut(), L"a cut is detected");
				Assert::AreEqual(0.0, MaxAbsDiff(out, in), L"cut: references restart (output == input)");
			}
			// Fades: the picture dims 6 % a frame (every tile changes: a cut) or 0.4 % a frame (below
			// the tiles' allowance: the frame mean's ramp); from the second ramp step on the
			// references restart.
			for (double rate : { 0.94, 0.996 })
			{
				Model model;
				bool fadeSeen = false;
				for (int t = 0; t < 6; ++t)
				{
					Image x = a;
					for (double& v : x.v) v = 64.0 + (v - 64.0) * std::pow(rate, t);
					const Image in = coded(x, t == 0);
					const Image out = model.Frame(in, Frame(10 + t));
					if (t >= 2)
					{
						fadeSeen = fadeSeen || model.LastWasCut();
						Assert::AreEqual(0.0, MaxAbsDiff(out, in), L"fade: references restart (output == input)");
					}
				}
				Assert::IsTrue(fadeSeen, L"the fade is detected");
			}
			// Forget, non-consecutive sequences, sequence 0.
			for (int kind = 0; kind < 3; ++kind)
			{
				Model model;
				model.Frame(coded(a, true), Frame(20));
				const Image in = coded(a, false);
				Image out;
				if (kind == 0) { model.Forget(); out = model.Frame(in, Frame(21)); }
				else if (kind == 1) out = model.Frame(in, Frame(25));
				else out = model.Frame(in, Frame(0));
				Assert::AreEqual(0.0, MaxAbsDiff(out, in), L"restart: output == input");
			}
			// Repeats reuse the frame's gains and never advance: I, B, B(repeat), B == I, B, B.
			{
				Model once, twice;
				const Image i0 = coded(a, true), b1 = coded(a, false);
				std::mt19937 g(7u);
				const Image b2 = Dctq(Sum(a, Grain(kW, kH, 2.0, false, g)), 24.0);
				once.Frame(i0, Frame(40));
				twice.Frame(i0, Frame(40));
				const Image o1 = once.Frame(b1, Frame(41));
				const Image t1 = twice.Frame(b1, Frame(41));
				const Image t1r = twice.Frame(b1, Frame(41));
				Assert::IsTrue(twice.LastWasRepeat());
				Assert::AreEqual(0.0, MaxAbsDiff(t1, t1r), L"a repeat gives the same picture");
				Assert::AreEqual(0.0, MaxAbsDiff(o1, t1), L"the same picture as without the repeat");
				Assert::IsTrue(MaxAbsDiff(o1, b1) > 0.1, L"the B-frame is restored");
				const Image o2 = once.Frame(b2, Frame(42));
				const Image t2 = twice.Frame(b2, Frame(42));
				Assert::AreEqual(0.0, MaxAbsDiff(o2, t2), L"the repeat did not advance the references");
			}
			// Hunt 3 F7: a repeat with ANOTHER picture (A moved 6 px: a phase picture, an extra)
			// leaves the references and the previous low band as they were: the next frame is the
			// same as without the repeat.
			{
				Model once, twice;
				const Image i0 = coded(a, true), b1 = coded(a, false);
				std::mt19937 g(9u);
				const Image b2 = Dctq(Sum(a, Grain(kW, kH, 2.0, false, g)), 24.0);
				Image moved(kW, kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x) moved.at(x, y) = b1.get(x - 6, y);
				once.Frame(i0, Frame(50));
				twice.Frame(i0, Frame(50));
				once.Frame(b1, Frame(51));
				twice.Frame(b1, Frame(51));
				twice.Frame(moved, Frame(51));
				Assert::IsTrue(twice.LastWasRepeat());
				Assert::AreEqual(0.0, MaxAbsDiff(once.Frame(b2, Frame(52)), twice.Frame(b2, Frame(52))),
					L"a repeat of another picture changes nothing for the next frame");
			}
		}

		TEST_METHOD(TextureRestoreIsRateIndependent)
		{
			// The same pictures at 24p (GOP 8) and 48p (each picture twice, GOP 16): the
			// references decay per second, so the gains at the same instants agree.
			std::mt19937 rng(111u);
			const Image base = Scene(kW, kH, rng);
			const Image iFrame = Dctq(base, 4.0), bFrame = Dctq(base, 24.0);
			Model m24, m48;
			for (int t = 0; t < 8; ++t)
			{
				const Image& in = t == 0 ? iFrame : bFrame;
				const Image o24 = m24.Frame(in, Frame(500 + t, 1.5, 24.0));
				m48.Frame(in, Frame(500 + 2 * t, 1.5, 48.0));
				const Image o48 = m48.Frame(in, Frame(501 + 2 * t, 1.5, 48.0));
				char text[120];
				snprintf(text, sizeof(text), "frame %d: 24p vs 48p max diff %.3g codes", t, MaxAbsDiff(o24, o48));
				Assert::IsTrue(MaxAbsDiff(o24, o48) < 1e-6, Wide(text).c_str());
			}
			// Unknown rate = 23.976 (reference): within a hair of 24.
			Model mu, m24b;
			for (int t = 0; t < 8; ++t)
			{
				const Image& in = t == 0 ? iFrame : bFrame;
				const Image a = mu.Frame(in, Frame(600 + t, 1.5, 0.0));
				const Image b = m24b.Frame(in, Frame(600 + t, 1.5, 24.0));
				Assert::IsTrue(MaxAbsDiff(a, b) < 0.05, L"unknown rate = the 23.976 reference");
			}
		}

		TEST_METHOD(TextureRestoreIsResolutionIndependent)
		{
			// A 2160-line-class picture and the same content at twice the size labelled with twice
			// the lines (4320, GrainScale 2): tiles, bands and gates scale with it, so the restored
			// share and the defocus gate agree.
			std::mt19937 rng(121u);
			const int w = 128, h = 96;
			const Image pic = Scene(w, h, rng);
			Image half = pic;   // the right half defocused
			const Image soft = Blur(pic, 3.5);
			for (int y = 0; y < h; ++y)
				for (int x = w / 2; x < w; ++x) half.at(x, y) = soft.at(x, y);
			// 2x: each picture pixel 2 x 2, then the same optics at twice the distance (0.6 px).
			Image big(2 * w, 2 * h);
			for (int y = 0; y < 2 * h; ++y)
				for (int x = 0; x < 2 * w; ++x) big.at(x, y) = half.at(x / 2, y / 2);
			big = Blur(big, 0.6);
			double share[2] = {}, defocusGain[2] = {};
			for (int k = 0; k < 2; ++k)
			{
				const Image& base = k == 0 ? half : big;
				const int bw = base.w, bh = base.h;
				Model model;
				for (int t = 0; t < 6; ++t)
				{
					TextureRestore::Params p = Frame(700 + t);
					// A4: Scale(planeLines) is 1080p-relative (1.0 at 1080p, 2.0 at 2160p, 4.0 at 4320p).
					p.planeLines = k == 0 ? 1080.0 : 2160.0;
					// The B-frames lose most of the fine band (the same loss at both sizes).
					const double s = k == 0 ? 1.0 : 2.0;
					Image in = base;
					if (t > 0)
					{
						const Image soft = Blur(base, 0.7 * s);
						for (size_t i = 0; i < in.v.size(); ++i) in.v[i] = base.v[i] - 0.6 * (base.v[i] - soft.v[i]);
					}
					const Image out = model.Frame(in, p);
					if (t == 0) continue;
					const BandEnergy ei = MeasureBands(in, bw / 16, bh / 8, bw / 2 - bw / 8, bh - bh / 8, k == 0 ? 1.0 : 2.0);
					const BandEnergy eo = MeasureBands(out, bw / 16, bh / 8, bw / 2 - bw / 8, bh - bh / 8, k == 0 ? 1.0 : 2.0);
					share[k] += (eo.e1 + eo.e2) / (ei.e1 + ei.e2) / 5.0;
					ForTilesIn(model, bw / 2 + bw / 8, 0, bw, bh, [&](const TextureRestoreModel::TileDebug& d) { defocusGain[k] = (std::max)(defocusGain[k], (std::max)(d.gT1, d.gT2) - 1.0); });
				}
				Assert::AreEqual(k == 0 ? 16 : 32, model.Tile(), L"the tile scales with 1080p-relative Scale (A4)");
			}
			Assert::AreEqual(4.0, TextureRestore::Scale(4320.0), 1e-12, L"A4: 8K reaches 4.0 scale");
			Assert::AreEqual(64, TextureRestore::TilePx(TextureRestore::Scale(4320.0)), L"A4: 8K tile scales to 64 px");
			char text[200];
			snprintf(text, sizeof(text), "in-focus band energy x%.3f (2160) x%.3f (4320 at 2x); defocused texture gain-1 %.4f / %.4f", share[0], share[1], defocusGain[0], defocusGain[1]);
			Log(text);
			Assert::IsTrue(share[0] > 1.02 && share[1] > 1.02, Wide(text).c_str());
			Assert::IsTrue(std::fabs(share[0] - share[1]) < 0.5 * (share[0] - 1.0) + 0.02, Wide(text).c_str());
			Assert::IsTrue(defocusGain[0] <= 1e-4 && defocusGain[1] <= 1e-4, Wide(text).c_str());
		}

		TEST_METHOD(TextureRestoreRespectsCap)
		{
			std::mt19937 rng(131u);
			const Image base = Scene(kW, kH, rng);
			for (double cap : { 1.0, 1.2, 1.5, 2.0, 3.0 })
			{
				Model model;
				double maxGain = 1.0;
				for (int t = 0; t < 8; ++t)
				{
					const Image in = Dctq(Sum(base, Grain(kW, kH, 2.0 * kCode8, false, rng)), t == 0 ? 2.0 : 40.0);
					const Image out = model.Frame(in, Frame(800 + t, cap));
					if (cap == 1.0) Assert::IsTrue(out.v == in.v, L"cap 1.0: the input bit for bit");
					for (const TextureRestoreModel::TileDebug& d : model.Debug())
						maxGain = (std::max)(maxGain, (std::max)(d.gG, (std::max)(d.gT1, d.gT2)));
				}
				char text[120];
				snprintf(text, sizeof(text), "cap %.2f: largest gain %.4f", cap, maxGain);
				Log(text);
				Assert::IsTrue(maxGain <= TextureRestore::EffectiveCap(cap) + 1e-12, Wide(text).c_str());
				if (cap >= 1.5) Assert::IsTrue(maxGain > 1.2, Wide(text).c_str());
			}
		}

		// ---- Real clip (VP_TEST_REAL_FOOTAGE\breathing: x265 CRF 24 / 32 of a clean 1536x768 source) ----
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreRealClipBreathing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreRealClipBreathing)
		{
			char* folderValue = nullptr;
			size_t folderLength = 0;
			std::string folder;
			if (_dupenv_s(&folderValue, &folderLength, "VP_TEST_REAL_FOOTAGE") == 0 && folderValue) folder = folderValue;
			std::free(folderValue);
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"TextureRestoreRealClipBreathing", !folder.empty(), "set VP_TEST_REAL_FOOTAGE"))
				return;
			const std::string dir = folder + "\\breathing\\";
			const int W = 1536, H = 768, N = 48;
			auto readLuma = [&](const std::string& name, int i, Image& y) {
				std::ifstream f(dir + name, std::ios::binary);
				if (!f) return false;
				f.seekg(static_cast<std::streamoff>(i) * W * H * 3, std::ios::beg);   // 4:2:0, 2 bytes a sample: W*H*1.5*2
				std::vector<uint16_t> raw(static_cast<size_t>(W) * H);
				f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size() * 2));
				if (!f) return false;
				y = Image(W, H);
				for (size_t k = 0; k < raw.size(); ++k) y.v[k] = raw[k];
				return true;
			};
			auto readTypes = [&](const std::string& name) {
				std::ifstream f(dir + name);
				std::vector<char> t;
				std::string s;
				while (f >> s) if (!s.empty() && (s[0] == 'I' || s[0] == 'P' || s[0] == 'B')) t.push_back(s[0]);
				return t;
			};
			auto psnr = [](double mse) { return 10.0 * std::log10(1023.0 * 1023.0 / (std::max)(mse, 1e-12)); };
			Image probe;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage,
				"TextureRestoreRealClipBreathing", readLuma("orig.yuv", 0, probe),
				"breathing clips not found under " + dir))
				return;
			for (int run = 0; run < 4; ++run)
			{
				const int crf = run < 2 ? 24 : 32;
				const bool withField = run % 2 == 1;
				const std::vector<char> types = readTypes("types" + std::to_string(crf) + ".txt");
				Assert::IsTrue(types.size() >= static_cast<size_t>(N), L"frame types");
				Model model;
				Image prevDec;
				double trusted = 0.0;
				double meanChange = 0.0, worstChange = 0.0, iChange = 0.0, bandIn = 0.0, bandOut = 0.0, bandOrig = 0.0, defocused = 0.0;
				int nb = 0;
				for (int i = 0; i < N; ++i)
				{
					Image orig, dec;
					Assert::IsTrue(readLuma("orig.yuv", i, orig) && readLuma("dec" + std::to_string(crf) + ".yuv", i, dec));
					TextureRestore::Params p = Frame(1000 + i);
					p.sourceHz = 24.0;
					Field field;
					const bool useField = withField && i > 0;
					if (useField)
					{
						field = BlockField(prevDec, dec);
						int nt = 0;
						for (size_t k = 2; k < field.v.size(); k += 4) nt += field.v[k] > 0.5f ? 1 : 0;
						trusted += static_cast<double>(nt) / (field.w * field.h) / (N - 1);
					}
					const Image out = model.Frame(dec, p, useField ? &field : nullptr);
					prevDec = dec;
					const double before = psnr(Mse(dec, orig, 0, 0, W, H)), after = psnr(Mse(out, orig, 0, 0, W, H));
					const double change = after - before;
					meanChange += change / N;
					worstChange = (std::min)(worstChange, change);
					int gated = 0;
					for (const TextureRestoreModel::TileDebug& d : model.Debug())
						gated += RampMath::Smoothstep<double>(TextureRestore::kFocusLo, TextureRestore::kFocusHi, d.F, RampMath::SmoothRule::Unguarded) < 0.5 ? 1 : 0;
					defocused += static_cast<double>(gated) / model.Debug().size() / N;
					if (types[i] == 'I') iChange = (std::max)(iChange, std::fabs(change));
					if (types[i] == 'B')
					{
						const BandEnergy eo = MeasureBands(orig, 16, 16, W - 16, H - 16), ei = MeasureBands(dec, 16, 16, W - 16, H - 16), eu = MeasureBands(out, 16, 16, W - 16, H - 16);
						bandOrig += eo.e1 + eo.e2; bandIn += ei.e1 + ei.e2; bandOut += eu.e1 + eu.e2;
						++nb;
					}
				}
				char text[400];
				snprintf(text, sizeof(text), "breathing CRF %d, %s: PSNR change mean %+.4f dB, worst %+.4f dB, I-frames |%.4f| dB; B-frame band (D1+D2) energy vs orig: in %.3f, out %.3f; tiles gated as defocused %.1f %%%s",
					crf, withField ? "block field" : "no vectors", meanChange, worstChange, iChange, bandIn / bandOrig, bandOut / bandOrig, 100.0 * defocused,
					withField ? (" (blocks trusted " + std::to_string(static_cast<int>(100.0 * trusted + 0.5)) + " %)").c_str() : "");
				Log(text);
				Assert::IsTrue(worstChange >= -0.35, Wide(text).c_str());
				Assert::IsTrue(meanChange >= -0.15, Wide(text).c_str());
				Assert::IsTrue(iChange <= 0.01, Wide(text).c_str());
				Assert::IsTrue(bandOut >= bandIn, Wide(text).c_str());
			}
		}
	};
}

// ---- GPU (shader against the model; timings). Never run by the agents: WARP or VP_TEST_GPU=hardware. ----
namespace TextureRestoreTestsNs
{
	// The scene readers of the shared cut / fade judge (registered fix D8); the default reader is replaced for the lifetime of a GpuDevice
	// (no skeleton store in the unit tests): no frame is a cut or a fade.
	bool NoCutReader(uint64_t, FrameAnalysis::Scene& scene) { scene = FrameAnalysis::Scene(); return true; }
	bool MissingReader(uint64_t, FrameAnalysis::Scene&) { return false; }
	uint64_t g_cutAt = 0;
	bool CutAtReader(uint64_t sequence, FrameAnalysis::Scene& scene)
	{
		scene = FrameAnalysis::Scene();
		scene.cut = sequence == g_cutAt;
		return true;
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
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			log = pl_log_create(PL_API_VER, &lp);
			std::string name;
			const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			Logger::WriteMessage(("texture restore GPU tests on: " + name).c_str());
			d3d11 = pl_d3d11_create(log, &params);
			if (!d3d11) return false;
			dispatch = pl_dispatch_create(log, d3d11->gpu);
			prevSceneReader = VpDetailRestore::DefaultSceneReader();
			savedSceneReader = true;
			VpDetailRestore::DefaultSceneReader() = &NoCutReader;
			return dispatch != nullptr;
		}
		pl_gpu Gpu() const { return d3d11->gpu; }
	};

	// 10-bit codes in a 16-bit plane (P010-like: bit_shift 6).
	pl_tex UploadLuma(pl_gpu gpu, const Image& y)
	{
		std::vector<uint16_t> data(y.v.size());
		for (size_t i = 0; i < data.size(); ++i)
			data[i] = static_cast<uint16_t>((std::min)(1023L, (std::max)(0L, std::lround(y.v[i]))) << 6);
		pl_tex_params p{};
		p.w = y.w; p.h = y.h; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.blit_src = true; p.initial_data = data.data();
		return pl_tex_create(gpu, &p);
	}

	pl_tex UploadField(pl_gpu gpu, const Field& f)
	{
		pl_tex_params p{};
		p.w = f.w; p.h = f.h; p.format = pl_find_named_fmt(gpu, "rgba32f"); p.sampleable = true; p.initial_data = f.v.data();
		return pl_tex_create(gpu, &p);
	}

	Image Quantised(const Image& y)
	{
		Image q(y.w, y.h);
		for (size_t i = 0; i < q.v.size(); ++i) q.v[i] = static_cast<double>((std::min)(1023L, (std::max)(0L, std::lround(y.v[i]))));
		return q;
	}

	struct TexScopeGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexScopeGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~TexScopeGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		TexScopeGuard(const TexScopeGuard&) = delete;
		TexScopeGuard& operator=(const TexScopeGuard&) = delete;
	};

	struct TexVecScopeGuard
	{
		pl_gpu gpu = nullptr;
		std::vector<pl_tex> texs;
		explicit TexVecScopeGuard(pl_gpu g) : gpu(g) {}
		~TexVecScopeGuard() { for (pl_tex& t : texs) if (gpu && t) pl_tex_destroy(gpu, &t); }
		TexVecScopeGuard(const TexVecScopeGuard&) = delete;
		TexVecScopeGuard& operator=(const TexVecScopeGuard&) = delete;
	};

	struct ScopedTrModule
	{
		pl_gpu gpu = nullptr;
		TextureRestore::Module mod;
		explicit ScopedTrModule(pl_gpu g) : gpu(g) {}
		~ScopedTrModule() { mod.Release(gpu); }
		ScopedTrModule(const ScopedTrModule&) = delete;
		ScopedTrModule& operator=(const ScopedTrModule&) = delete;
	};

	struct ScopedArenaRelease
	{
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>& arena;
		explicit ScopedArenaRelease(VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>& a) : arena(a) {}
		~ScopedArenaRelease() { arena.Release(); }
		ScopedArenaRelease(const ScopedArenaRelease&) = delete;
		ScopedArenaRelease& operator=(const ScopedArenaRelease&) = delete;
	};

	struct ScopedGeneralRateReset
	{
		const char* site = nullptr;
		explicit ScopedGeneralRateReset(const char* s) : site(s) {}
		~ScopedGeneralRateReset() { if (site) GeneralRate::MarkMeasured(site); }
		ScopedGeneralRateReset(const ScopedGeneralRateReset&) = delete;
		ScopedGeneralRateReset& operator=(const ScopedGeneralRateReset&) = delete;
	};

	Image Download(pl_gpu gpu, pl_tex tex)
	{
		Assert::IsNotNull(gpu, L"Download: gpu must not be null");
		Assert::IsNotNull(tex, L"Download: source texture must not be null");
		Assert::IsNotNull(tex->params.format, L"Download: source texture format must not be null");
		pl_tex_params rp{};
		rp.w = tex->params.w; rp.h = tex->params.h; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
		TexScopeGuard readable(gpu, pl_tex_create(gpu, &rp));
		Assert::IsNotNull(readable.tex, L"Download: host-readable staging texture creation failed");
		pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable.tex;
		Assert::IsTrue(tex->params.blit_src && readable.tex->params.blit_dst, L"Download: pl_tex_blit requires blit_src/blit_dst");
		pl_tex_blit(gpu, &bp);
		const int nc = tex->params.format->num_components;
		std::vector<uint16_t> raw(static_cast<size_t>(rp.w) * rp.h * nc, 0u);
		pl_tex_transfer_params d{}; d.tex = readable.tex; d.ptr = raw.data();
		Assert::IsTrue(pl_tex_download(gpu, &d), L"Download: pl_tex_download failed");
		Image out(rp.w, rp.h);
		for (size_t i = 0; i < out.v.size(); ++i) out.v[i] = raw[i * static_cast<size_t>(nc)] / 64.0;
		return out;
	}

	pl_frame LumaFrame(pl_tex tex)
	{
		pl_frame f{};
		f.num_planes = 1;
		f.planes[0].texture = tex; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
		f.repr.sys = PL_COLOR_SYSTEM_BT_709; f.repr.levels = PL_COLOR_LEVELS_LIMITED;
		f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
		f.color = pl_color_space_bt709;
		return f;
	}

	// Shared P11/P10 GPU memo test rig (P11TestMemoRig.h, RP-21) and consolidated P11 CPU reference model (TextureRestoreModel.h, RP-02).
	using VpvTestSupport::P11MemoRig;
	using TextureRestoreModel::P11CpuModel;

	TEST_CLASS(TextureRestoreGpuTests)
	{
	public:
		TEST_METHOD(TextureRestoreGpuMatchesModel)
		{
			// The shader follows the CPU model (same inputs, 10-bit codes in a 16-bit plane) within
			// half a code on 99.9 % of the pixels and 2 codes everywhere, over a coded GOP with
			// grain, with and without a field (static left half, right half panning 3 px a frame).
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(151u);
			const Image big = Scene(kW + 64, kH, rng);
			const int fw = (kW + 15) / 16, fh = (kH + 15) / 16;
			Field moving(fw, fh, 0.0f, 0.0f, 1.0f);
			for (int y = 0; y < fh; ++y)
				for (int x = fw / 2; x < fw; ++x) moving.at(x, y)[0] = 3.0f;
			TexScopeGuard fieldTex(gpu, UploadField(gpu, moving));
			Assert::IsNotNull(fieldTex.tex);
			for (int withField = 0; withField < 2; ++withField)
			{
				P11MemoRig p11Rig(gpu);
				ScopedTrModule module(gpu);
				P11CpuModel model;
				for (int t = 0; t < 10; ++t)
				{
					Image f(kW, kH);
					for (int y = 0; y < kH; ++y)
						for (int x = 0; x < kW; ++x)
							f.at(x, y) = x < kW / 2 ? big.at(x, y) : big.at((std::min)(kW + 63, x + 60 - 3 * t), y);
					const Image in = Quantised(Dctq(Sum(f, Grain(kW, kH, 1.5 * kCode8, true, rng)), IsI(t, 8) ? 4.0 : 24.0));
					TexScopeGuard tex(gpu, UploadLuma(gpu, in));
					Assert::IsNotNull(tex.tex);
					p11Rig.Offer(static_cast<uint64_t>(900 + t), in);
					TextureRestore::Params p = Frame(900 + t);
					p.sceneReader = &NoCutReader;   // D8: module and model follow the same shared verdict (no cut)
					p.memo = &p11Rig.memo;
					if (withField) { p.field = fieldTex.tex; p.fieldScale = 1.0; }
					pl_frame out{};
					Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p, out), Wide(module.mod.LastError()).c_str());
					const Image gpuOut = Download(gpu, out.planes[0].texture);
					const Image cpuOut = model.Frame(in, p, withField ? &moving : nullptr);
					int over = 0;
					double worst = 0.0;
					for (size_t i = 0; i < gpuOut.v.size(); ++i)
					{
						const double d = std::fabs(gpuOut.v[i] - cpuOut.v[i]);
						worst = (std::max)(worst, d);
						over += d > 0.5 ? 1 : 0;
					}
					char text[160];
					snprintf(text, sizeof(text), "%s frame %d: worst %.3f codes, %d px over 0.5", withField ? "field" : "no field", t, worst, over);
					Logger::WriteMessage(text);
					Assert::IsTrue(worst <= 2.0, Wide(text).c_str());
					Assert::IsTrue(over <= static_cast<int>(gpuOut.v.size() / 1000), Wide(text).c_str());
				}
				// cap 1.0: the source frame itself.
				{
					TexScopeGuard tex(gpu, UploadLuma(gpu, Image(kW, kH, 300.0)));
					Assert::IsNotNull(tex.tex);
					TextureRestore::Params p = Frame(990, 1.0);
					pl_frame out{};
					Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p, out));
					Assert::IsTrue(out.planes[0].texture == tex.tex, L"cap 1.0 returns the input");
				}
			}
		}

		// SW-REPAIR TR-12 (lows-repair-colour-plan.md s4; P6-RATE contract in RateAssumedTests.cpp): an unknown content rate
		// (Params::sourceHz 0) falls back to kReferenceHz for the reference decay. That assumption must be visible: the module
		// goes through GeneralRate::NoteFallback with the site "texture_restore", so the site is listed by
		// GeneralRate::AssumedRatesSnapshot() (FallbackCatalog::RateAssumed) with kReferenceHz while the rate is unknown, and
		// removed once it is measured again. The value itself is unchanged: sourceHz 0 gives exactly the pictures of
		// sourceHz = kReferenceHz. RED at e25669215: nothing lists the site (the fallback was silent).
		// Negative control: the same frames with a measured rate only (24 Hz, then kReferenceHz itself) never list the site.
		// The registry is process-wide: the site is cleared first (an earlier module may have left it listed), and the
		// measured-only run comes after the run that ends measured.
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreUnknownSourceRateIsListedAsAssumedRate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreUnknownSourceRateIsListedAsAssumedRate)
		{
			const char* const site = "texture_restore";
			ScopedGeneralRateReset rateReset(site);
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			constexpr int kPhase = 4, kFrames = 3 * kPhase;   // measured, unknown, measured again
			std::mt19937 rng(1212u);
			const Image scene = Scene(kW, kH, rng);
			std::vector<Image> inputs;
			TexVecScopeGuard textures(gpu);
			for (int t = 0; t < kFrames; ++t)
			{
				inputs.push_back(Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, true, rng)), IsI(t, 8) ? 4.0 : 24.0)));
				textures.texs.push_back(UploadLuma(gpu, inputs.back()));
				Assert::IsNotNull(textures.texs.back());
			}
			auto listedHz = [&](double& hz) {
				for (const GeneralRate::AssumedRate& entry : GeneralRate::AssumedRatesSnapshot())
					if (entry.site == site)
					{
						hz = entry.hz;
						return true;
					}
				return false;
			};
			// One run over the frames; `unknownHz` is the sourceHz of the middle phase. Checks the listing after every frame.
			auto run = [&](double unknownHz, bool expectListed, std::vector<Image>& outputs) {
				P11MemoRig rig(gpu);
				ScopedTrModule module(gpu);
				for (int t = 0; t < kFrames; ++t)
				{
					const uint64_t sequence = 1200u + static_cast<uint64_t>(t);
					rig.Offer(sequence, inputs[static_cast<size_t>(t)]);
					const bool middle = t >= kPhase && t < 2 * kPhase;
					TextureRestore::Params p = Frame(sequence, TextureRestore::kDefaultCap, middle ? unknownHz : 24.0);
					p.sceneReader = &NoCutReader;
					p.memo = &rig.memo;
					pl_frame out{};
					Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(textures.texs[static_cast<size_t>(t)]), p, out),
						Wide(module.mod.LastError()).c_str());
					outputs.push_back(Download(gpu, out.planes[0].texture));
					double hz = 0.0;
					const bool listed = listedHz(hz);
					char text[160];
					snprintf(text, sizeof(text), "frame %d, sourceHz %.3f: site %s (%.3f Hz)", t, p.sourceHz, listed ? "listed" : "not listed", hz);
					Logger::WriteMessage(text);
					if (middle && expectListed)
					{
						Assert::IsTrue(listed, (L"sourceHz 0: \"texture_restore\" is listed as an assumed rate; " + Wide(text)).c_str());
						Assert::AreEqual(TextureRestore::kReferenceHz, hz, 0.0, L"the assumed value is kReferenceHz, unchanged");
					}
					else
						Assert::IsFalse(listed, (L"a measured rate is never listed (and measuring again removes it); " + Wide(text)).c_str());
				}
			};
			GeneralRate::MarkMeasured(site);
			std::vector<Image> unknown, measured;
			run(0.0, true, unknown);
			run(TextureRestore::kReferenceHz, false, measured);   // negative control: measured only, the same value
			for (size_t t = 0; t < unknown.size(); ++t)
				Assert::AreEqual(0.0, MaxAbsDiff(unknown[t], measured[t]), 0.0, L"the fallback value is unchanged: sourceHz 0 == kReferenceHz");
		}

		TEST_METHOD(TextureRestoreGpuSceneVerdictRestartsAndMissingIsCounted)
		{
			// Registered fix D8: the references restart on the shared judge's verdict (cut) and on a missing scene record (counted), never on a
			// private judgement; with no verdict the restoration acts on the coarse frame that follows a fine one. The model follows the
			// reader the same way (Params::sceneReader set) and applies the retired tile law as the test reference otherwise.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(77u);
			const Image scene = Scene(kW, kH, rng);
			const Image fine = Quantised(Dctq(scene, 4.0)), coarse = Quantised(Dctq(scene, 24.0));
			TexScopeGuard fineTex(gpu, UploadLuma(gpu, fine)), coarseTex(gpu, UploadLuma(gpu, coarse));
			Assert::IsTrue(fineTex.tex != nullptr && coarseTex.tex != nullptr);
			auto run = [&](VpDetailRestore::SceneReaderFn reader, double& change, unsigned long long& missing) {
				P11MemoRig p11Rig(gpu);
				ScopedTrModule module(gpu);
				p11Rig.Offer(1u, fine);
				p11Rig.Offer(2u, coarse);
				TextureRestore::Params p1 = Frame(1), p2 = Frame(2);
				p1.sceneReader = p2.sceneReader = reader;
				p1.memo = p2.memo = &p11Rig.memo;
				pl_frame o1{}, o2{};
				Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(fineTex.tex), p1, o1), Wide(module.mod.LastError()).c_str());
				Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(coarseTex.tex), p2, o2), Wide(module.mod.LastError()).c_str());
				change = MaxAbsDiff(Download(gpu, o2.planes[0].texture), coarse);
				missing = module.mod.SceneMissing();
			};
			double changeNone = 0.0, changeCut = 0.0, changeMissing = 0.0;
			unsigned long long missNone = 0, missCut = 0, missMissing = 0;
			run(&NoCutReader, changeNone, missNone);
			g_cutAt = 2;
			run(&CutAtReader, changeCut, missCut);
			run(&MissingReader, changeMissing, missMissing);
			Assert::IsTrue(changeNone > 0.01, L"no verdict: the restoration acts on the coarse frame");
			Assert::IsTrue(changeCut < 0.01, L"the shared judge's cut restarts the references: output is the input");
			Assert::IsTrue(changeMissing < 0.01, L"no scene record: restart, output is the input");
			Assert::AreEqual(0ull, missNone);
			Assert::AreEqual(0ull, missCut);
			Assert::AreEqual(1ull, missMissing, L"the missing record is counted");
		}

		// GF-P5 S5: a stage that starts over (Forget) has no scene verdict yet: the "no scene record" state of the last frame and
		// its history keep are cleared, not left on the status line.
		TEST_METHOD(TextureRestoreForgetClearsTheSceneJudgeState)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(77u);
			const Image scene = Scene(kW, kH, rng);
			const Image qImg = Quantised(Dctq(scene, 4.0));
			TexScopeGuard tex(gpu, UploadLuma(gpu, qImg));
			Assert::IsNotNull(tex.tex);
			P11MemoRig p11Rig(gpu);
			ScopedTrModule module(gpu);
			for (uint64_t sequence = 1; sequence <= 2; ++sequence)
			{
				p11Rig.Offer(sequence, qImg);
				TextureRestore::Params p = Frame(sequence);
				p.memo = &p11Rig.memo;
				p.sceneReader = &MissingReader;   // no scene record
				pl_frame out{};
				Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p, out), Wide(module.mod.LastError()).c_str());
			}
			Assert::IsTrue(module.mod.SceneJudgeUnavailable(), L"precondition: the last frame had no scene record");
			module.mod.Forget();
			Assert::IsFalse(module.mod.SceneJudgeUnavailable(), L"Forget clears the scene-judge fallback");
			Assert::AreEqual(1.0f, module.mod.LastHistoryKeep(), 1e-6f, L"and the history keep");
		}

		// GF-P5 S5: a self-restart frame (a sequence gap: restartAll) asks no scene verdict, so the previous frame's "no scene record"
		// state is not carried over: not unavailable, keep 0.
		TEST_METHOD(TextureRestoreSelfRestartFrameClearsTheSceneJudgeState)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(77u);
			const Image scene = Scene(kW, kH, rng);
			const Image qImg = Quantised(Dctq(scene, 4.0));
			TexScopeGuard tex(gpu, UploadLuma(gpu, qImg));
			Assert::IsNotNull(tex.tex);
			P11MemoRig p11Rig(gpu);
			ScopedTrModule module(gpu);
			const uint64_t sequences[3] = { 1, 2, 9 };   // the last one is not the next frame: it restarts on its own
			for (int k = 0; k < 3; ++k)
			{
				p11Rig.Offer(sequences[k], qImg);
				TextureRestore::Params p = Frame(sequences[k]);
				p.memo = &p11Rig.memo;
				p.sceneReader = &MissingReader;   // no scene record
				pl_frame out{};
				Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p, out), Wide(module.mod.LastError()).c_str());
				if (k == 1)
					Assert::IsTrue(module.mod.SceneJudgeUnavailable(), L"precondition: a consecutive frame without a record is unavailable");
			}
			Assert::IsFalse(module.mod.SceneJudgeUnavailable(), L"the self-restart frame is not unavailable");
			Assert::AreEqual(0.0f, module.mod.LastHistoryKeep(), 1e-6f, L"its history keep is 0");
		}

		TEST_METHOD(TextureRestoreGpuRepeatOfAnotherPictureKeepsTheReferences)
		{
			// Hunt 3 F7: a repeat whose picture is another one (a Stage B phase picture, an extra:
			// A moved 4 px) writes its own low bands; the next new frame still compares against A's
			// (its low-band change veto and cut test). The repeat and every later frame follow the
			// model (half a code on 99.9 % of the pixels, 2 codes everywhere).
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(171u);
			const Image a = Scene(kW + 8, kH, rng);
			P11MemoRig p11Rig(gpu);
			ScopedTrModule module(gpu);
			P11CpuModel model;
			auto check = [&](const Image& in, const TextureRestore::Params& p, const char* what) {
				TexScopeGuard tex(gpu, UploadLuma(gpu, in));
				Assert::IsNotNull(tex.tex);
				pl_frame out{};
				Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p, out), Wide(module.mod.LastError()).c_str());
				const Image gpuOut = Download(gpu, out.planes[0].texture);
				const Image cpuOut = model.Frame(in, p);
				int over = 0;
				double worst = 0.0;
				for (size_t i = 0; i < gpuOut.v.size(); ++i)
				{
					const double d = std::fabs(gpuOut.v[i] - cpuOut.v[i]);
					worst = (std::max)(worst, d);
					over += d > 0.5 ? 1 : 0;
				}
				char text[160];
				snprintf(text, sizeof(text), "%s: worst %.3f codes, %d px over 0.5", what, worst, over);
				Logger::WriteMessage(text);
				Assert::IsTrue(worst <= 2.0 && over <= static_cast<int>(gpuOut.v.size() / 1000), Wide(text).c_str());
			};
			for (int t = 0; t < 7; ++t)
			{
				Image f(kW, kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x) f.at(x, y) = a.at(x + 4, y);
				const Image in = Quantised(Dctq(Sum(f, Grain(kW, kH, 1.5 * kCode8, true, rng)), IsI(t, 8) ? 4.0 : 24.0));
				p11Rig.Offer(static_cast<uint64_t>(1100 + t), in);
				TextureRestore::Params p = Frame(1100 + t);
				p.sceneReader = &NoCutReader;   // D8: the model follows the same shared verdict as the module
				p.memo = &p11Rig.memo;
				char what[64];
				snprintf(what, sizeof(what), "frame %d", t);
				check(in, p, what);
				if (t == 3)
				{
					Image moved(kW, kH);
					for (int y = 0; y < kH; ++y)
						for (int x = 0; x < kW; ++x) moved.at(x, y) = in.get(x - 4, y);
					check(moved, p, "repeat of frame 3, moved 4 px");
				}
			}
		}

		TEST_METHOD(TextureRestoreGpuForeignGeometryKeepsTheReferences)
		{
			// Hunt 3 (crossfade lead): the path being left (a half-size plane) takes the frame's
			// gains with its own bands; the main path's references are untouched.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(181u);
			const Image a = Scene(kW, kH, rng);
			P11MemoRig p11Rig(gpu);
			ScopedTrModule module(gpu);
			P11CpuModel model;
			double worstMain = 0.0, worstForeign = 0.0;
			for (int t = 0; t < 6; ++t)
			{
				const Image in = Quantised(Dctq(Sum(a, Grain(kW, kH, 1.5 * kCode8, true, rng)), IsI(t, 8) ? 4.0 : 24.0));
				p11Rig.Offer(static_cast<uint64_t>(1200 + t), in);
				TextureRestore::Params p = Frame(1200 + t);
				p.sceneReader = &NoCutReader;   // D8: the model follows the same shared verdict as the module
				p.memo = &p11Rig.memo;
				TexScopeGuard tex(gpu, UploadLuma(gpu, in));
				Assert::IsNotNull(tex.tex);
				pl_frame out{};
				Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p, out), Wide(module.mod.LastError()).c_str());
				const Image cpuOut = model.Frame(in, p);
				Image halfPic(kW / 2, kH / 2);
				for (int y = 0; y < halfPic.h; ++y)
					for (int x = 0; x < halfPic.w; ++x)
						halfPic.at(x, y) = std::round(0.25 * (in.at(2 * x, 2 * y) + in.at(2 * x + 1, 2 * y) + in.at(2 * x, 2 * y + 1) + in.at(2 * x + 1, 2 * y + 1)));
				TextureRestore::Params pf = p;
				pf.planeLines = kH / 2;
				TexScopeGuard stex(gpu, UploadLuma(gpu, halfPic));
				Assert::IsNotNull(stex.tex);
				pl_frame foreign{};
				Assert::IsTrue(module.mod.ApplyForeign(gpu, dev.dispatch, LumaFrame(stex.tex), pf, foreign), Wide(module.mod.LastError()).c_str());
				Assert::IsTrue(foreign.planes[0].texture != out.planes[0].texture, L"its own output texture");
				const Image fo = Download(gpu, foreign.planes[0].texture), fm = model.ForeignFrame(halfPic, pf);
				for (size_t i = 0; i < fo.v.size(); ++i) worstForeign = (std::max)(worstForeign, std::fabs(fo.v[i] - fm.v[i]));
				const Image mo = Download(gpu, out.planes[0].texture);
				for (size_t i = 0; i < mo.v.size(); ++i) worstMain = (std::max)(worstMain, std::fabs(mo.v[i] - cpuOut.v[i]));
			}
			char text[160];
			snprintf(text, sizeof(text), "foreign geometry: worst %.3f codes (foreign), %.3f (main)", worstForeign, worstMain);
			Logger::WriteMessage(text);
			Assert::IsTrue(worstForeign <= 2.0 && worstMain <= 2.0, Wide(text).c_str());
		}

		TEST_METHOD(TextureRestoreGpuArenaIsByteIdentical)
		{
			// SA1: the per-frame temporaries from the scratch arena change nothing: the same inputs through
			// a module without an arena and a module with one give exactly equal planes (main and foreign
			// geometry, with and without a field, a repeated frame included).
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(191u);
			const Image big = Scene(kW + 64, kH, rng);
			const int fw = (kW + 15) / 16, fh = (kH + 15) / 16;
			Field moving(fw, fh, 0.0f, 0.0f, 1.0f);
			for (int y = 0; y < fh; ++y)
				for (int x = fw / 2; x < fw; ++x) moving.at(x, y)[0] = 3.0f;
			TexScopeGuard fieldTex(gpu, UploadField(gpu, moving));
			Assert::IsNotNull(fieldTex.tex);
			for (int withField = 0; withField < 2; ++withField)
			{
				VpSkeleton::PlTexBackend backend(gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				ScopedArenaRelease arenaGuard(arena);
				const auto requests = TextureRestore::ArenaRequests(gpu, kW, kH, kW / 2, kH / 2);
				Assert::IsFalse(requests.empty(), L"the float formats map to arena formats");
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(requests, VpSkeleton::Tier::T2)), L"arena reserve");
				P11MemoRig p11Rig(gpu);
				ScopedTrModule a(gpu), b(gpu);
				int frames = 0;
				for (int t = 0; t < 8; ++t)
				{
					const int src = t == 4 ? 3 : t;   // frame 4 repeats frame 3 (same sequence, same picture)
					Image f(kW, kH);
					for (int y = 0; y < kH; ++y)
						for (int x = 0; x < kW; ++x)
							f.at(x, y) = x < kW / 2 ? big.at(x, y) : big.at((std::min)(kW + 63, x + 60 - 3 * src), y);
					std::mt19937 grainRng(5000u + static_cast<unsigned>(src));
					const Image in = Quantised(Dctq(Sum(f, Grain(kW, kH, 1.5 * kCode8, true, grainRng)), IsI(src, 8) ? 4.0 : 24.0));
					if (t != 4) p11Rig.Offer(static_cast<uint64_t>(1300 + src), in);
					TextureRestore::Params pa = Frame(1300 + src);
					pa.sceneReader = &NoCutReader;
					pa.memo = &p11Rig.memo;
					if (withField) { pa.field = fieldTex.tex; pa.fieldScale = 1.0; }
					TextureRestore::Params pb = pa;
					pb.arena = &arena;
					TexScopeGuard tex(gpu, UploadLuma(gpu, in));
					Assert::IsNotNull(tex.tex);
					pl_frame outA{}, outB{};
					arena.BeginFrame();
					Assert::IsTrue(a.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), pa, outA), Wide(a.mod.LastError()).c_str());
					Assert::IsTrue(b.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), pb, outB), Wide(b.mod.LastError()).c_str());
					Assert::IsFalse(b.mod.ScratchShort(), L"no shortage");
					const Image ia = Download(gpu, outA.planes[0].texture), ib = Download(gpu, outB.planes[0].texture);
					Assert::IsTrue(ia.v == ib.v, (L"arena output equals private output, main, frame " + std::to_wstring(t)).c_str());
					// The foreign geometry on the half-size picture.
					Image halfPic(kW / 2, kH / 2);
					for (int y = 0; y < halfPic.h; ++y)
						for (int x = 0; x < halfPic.w; ++x)
							halfPic.at(x, y) = std::round(0.25 * (in.at(2 * x, 2 * y) + in.at(2 * x + 1, 2 * y) + in.at(2 * x, 2 * y + 1) + in.at(2 * x + 1, 2 * y + 1)));
					TextureRestore::Params fa = pa, fb = pb;
					fa.planeLines = kH / 2;
					fb.planeLines = kH / 2;
					TexScopeGuard stex(gpu, UploadLuma(gpu, halfPic));
					Assert::IsNotNull(stex.tex);
					pl_frame foreignA{}, foreignB{};
					Assert::IsTrue(a.mod.ApplyForeign(gpu, dev.dispatch, LumaFrame(stex.tex), fa, foreignA), Wide(a.mod.LastError()).c_str());
					Assert::IsTrue(b.mod.ApplyForeign(gpu, dev.dispatch, LumaFrame(stex.tex), fb, foreignB), Wide(b.mod.LastError()).c_str());
					Assert::IsFalse(b.mod.ScratchShort(), L"no foreign shortage");
					const Image fiA = Download(gpu, foreignA.planes[0].texture), fiB = Download(gpu, foreignB.planes[0].texture);
					Assert::IsTrue(fiA.v == fiB.v, (L"arena output equals private output, foreign, frame " + std::to_wstring(t)).c_str());
					++frames;
				}
				char text[160];
				snprintf(text, sizeof(text), "%s: %d frames identical, arena acquired %llu, exhausted %llu, shed %llu", withField ? "field" : "no field", frames,
					static_cast<unsigned long long>(arena.Acquired()), static_cast<unsigned long long>(arena.Exhausted()), static_cast<unsigned long long>(arena.Shed()));
				Logger::WriteMessage(text);
				Assert::AreEqual(uint64_t(0), arena.Exhausted(), L"the arena never ran short");
				Assert::IsFalse(arena.FrameDecision().engaged, L"scratch_arena released");
				Assert::IsTrue(arena.Acquired() > 0, L"the arena was really used");
				Assert::IsTrue(b.mod.Failures() == 0 && a.mod.Failures() == 0, L"no failures");
			}
		}

		TEST_METHOD(TextureRestoreGpuArenaShortageIsVisibleAndRecovers)
		{
			// SA1: no scratch texture (empty plan, or the tier shed) = texture restore visibly off for that
			// frame (Apply false, ScratchShort, scratch_arena engaged, the failure counted); cap 1.0 needs
			// no arena; the next frame with a proper plan restarts by itself and equals a private module.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(201u);
			const Image a = Scene(kW, kH, rng);
			const Image in = Quantised(Dctq(Sum(a, Grain(kW, kH, 1.5 * kCode8, true, rng)), 24.0));
			TexScopeGuard tex(gpu, UploadLuma(gpu, in));
			Assert::IsNotNull(tex.tex);
			P11MemoRig p11Rig(gpu);
			p11Rig.Offer(1400u, in);
			p11Rig.Offer(1402u, in);
			const auto requests = TextureRestore::ArenaRequests(gpu, kW, kH);
			Assert::IsFalse(requests.empty(), L"the float formats map to arena formats");
			for (int tierCase = 0; tierCase < 2; ++tierCase)
			{
				VpSkeleton::PlTexBackend backend(gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				ScopedArenaRelease arenaGuard(arena);
				// 0: an empty plan; 1: a plan whose tier (T0) is below TextureRestore's (T1): shed.
				if (tierCase == 0)
					arena.Reserve(VpSkeleton::PlanArena(std::vector<VpSkeleton::ArenaRequest>(), VpSkeleton::Tier::T2));
				else
					arena.Reserve(VpSkeleton::PlanArena(requests, VpSkeleton::Tier::T0));
				ScopedTrModule module(gpu);
				TextureRestore::Params p = Frame(1400);
				p.memo = &p11Rig.memo;
				p.arena = &arena;
				pl_frame out{};
				arena.BeginFrame();
				const unsigned long long before = module.mod.Failures();
				Assert::IsFalse(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p, out), L"no scratch texture: Apply fails");
				Assert::IsTrue(module.mod.ScratchShort(), L"ScratchShort");
				Assert::IsTrue(module.mod.LastError().rfind("scratch memory short", 0) == 0, Wide(module.mod.LastError()).c_str());
				Assert::AreEqual(before + 1, module.mod.Failures(), L"one failure counted");
				const FallbackCatalog::Decision d = arena.FrameDecision();
				Assert::IsTrue(d.engaged && d.id == "scratch_arena", L"scratch_arena engaged");
				Assert::IsTrue(d.reason.find("texture_restore") != std::string::npos, Wide(d.reason).c_str());
				if (tierCase == 1)
					Assert::IsTrue(arena.Shed() > 0, L"shed by tier");
				else
					Assert::IsTrue(arena.Shed() > 0 || arena.Exhausted() > 0, L"counted");
				// cap 1.0 needs no arena: the input itself.
				{
					TextureRestore::Params p1 = Frame(1401, 1.0);
					p1.arena = &arena;
					pl_frame same{};
					Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p1, same));
					Assert::IsTrue(same.planes[0].texture == tex.tex, L"cap 1.0 returns the input");
					Assert::IsFalse(module.mod.ScratchShort(), L"ScratchShort reset by the next call");
				}
				// Recovery: a proper plan, a new frame, the failure made the next Apply restart.
				arena.BeginFrame();
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(requests, VpSkeleton::Tier::T2)), L"arena reserve");
				Assert::IsFalse(arena.FrameDecision().engaged, L"released after BeginFrame");
				TextureRestore::Params p2 = Frame(1402);
				p2.memo = &p11Rig.memo;
				p2.arena = &arena;
				pl_frame out2{};
				Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), p2, out2), Wide(module.mod.LastError()).c_str());
				Assert::IsFalse(module.mod.ScratchShort(), L"recovered");
				Assert::IsFalse(arena.FrameDecision().engaged, L"no shortage after recovery");
				const Image got = Download(gpu, out2.planes[0].texture);
				ScopedTrModule fresh(gpu);
				TextureRestore::Params pf = Frame(1402);
				pf.memo = &p11Rig.memo;
				pl_frame outF{};
				Assert::IsTrue(fresh.mod.Apply(gpu, dev.dispatch, LumaFrame(tex.tex), pf, outF), Wide(fresh.mod.LastError()).c_str());
				const Image want = Download(gpu, outF.planes[0].texture);
				Assert::IsTrue(got.v == want.v, L"the recovered frame equals a private-texture module's");
				Logger::WriteMessage(tierCase == 0 ? "empty plan: visible, recovered" : "tier shed: visible, recovered");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreGpuTiming)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreGpuTiming)
		{
			// Hardware only (VP_TEST_GPU=hardware) + opt-in Bench (VP_TEST_BENCH=1): Apply at 3840x2160
			// and 1920x1080 with live P11 band energies bound (real GPU passes, never 0-pass early return).
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
				"TextureRestoreGpuTiming", HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
				return;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"TextureRestoreGpuTiming", ExtendedRangeGpuProbe::OnHardwareGpu(), "needs VP_TEST_GPU=hardware"))
				return;
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const int sizes[2][2] = { { 3840, 2160 }, { 1920, 1080 } };
			for (const auto& s : sizes)
			{
				std::mt19937 rng(161u);
				Image sharp(s[0], s[1]), coarse(s[0], s[1]);
				std::normal_distribution<double> n(0.0, 8.0);
				for (int yy = 0; yy < s[1]; ++yy)
					for (int x = 0; x < s[0]; ++x)
					{
						const double base = 400.0 + 100.0 * std::sin(x * 0.05) * std::cos(yy * 0.03);
						sharp.at(x, yy) = base + n(rng);
						coarse.at(x, yy) = base + 0.5 * n(rng);
					}
				TexScopeGuard texSharp(gpu, UploadLuma(gpu, sharp));
				TexScopeGuard texCoarse(gpu, UploadLuma(gpu, coarse));
				Assert::IsTrue(texSharp.tex != nullptr && texCoarse.tex != nullptr);

				// Pre-upload 2 P11 band-energy slots before timing so CPU GrainSplit::Compute stays outside the timed loop.
				P11MemoRig p11Rig(gpu);
				p11Rig.Offer(0u, sharp, true);
				p11Rig.Offer(1u, coarse, true);
				Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
				VpSkeleton::SkeletonMemo timingMemo;
				struct TimingMemoScope
				{
					VpSkeleton::SkeletonMemo& m;
					Vpv::Skeleton::OwnerGpuDevice& d;
					~TimingMemoScope() { m.ReleaseGpuSpots(); d.Release(); }
				} timingMemoScope{ timingMemo, ownerDev };
				int hostTag = 0;
				timingMemo.SetHost(&hostTag);
				timingMemo.SetRenderThread(std::this_thread::get_id());
				timingMemo.SetGpuDispatcherPresent(true);
				timingMemo.SetGpuBudget(true, uint64_t(1) << 28);
				timingMemo.SetGpuDevice(&ownerDev);
				VpSkeleton::OwnerFill fill;
				fill.view = true;
				fill.frameScoped = true;
				fill.fill = [&p11Rig](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					const auto& sl = p11Rig.slots[static_cast<size_t>(req.seq & 1u)];
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(sl.s2));
					out.gpu.view = const_cast<void*>(static_cast<const void*>(sl.s4));
					out.gpu.width = static_cast<uint32_t>(sl.gw);
					out.gpu.height = static_cast<uint32_t>(sl.gh);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(timingMemo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(fill))
					== VpSkeleton::SkeletonMemo::Registration::Registered);

				ScopedTrModule module(gpu);
				std::vector<double> ms;
				for (int k = 0; k < 40; ++k)
				{
					pl_tex inTex = (k % 2 == 0) ? texSharp.tex : texCoarse.tex;
					TextureRestore::Params p = Frame(2000u + static_cast<uint64_t>(k));
					p.sceneReader = &NoCutReader;
					p.memo = &timingMemo;
					pl_frame out{};
					pl_gpu_finish(gpu);
					const auto t0 = std::chrono::steady_clock::now();
					Assert::IsTrue(module.mod.Apply(gpu, dev.dispatch, LumaFrame(inTex), p, out), Wide(module.mod.LastError()).c_str());
					pl_gpu_finish(gpu);
					const auto t1 = std::chrono::steady_clock::now();
					Assert::IsTrue(out.planes[0].texture != inTex, L"Apply must dispatch GPU passes (not 0-pass early return)");
					timingMemo.OnSeal(p.sequence);
					if (k >= 8) ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
				}
				Assert::AreEqual(40ull, module.mod.P11EnergyHits(), L"all 40 timed frames must hit live P11");
				Assert::AreEqual(0ull, module.mod.P11EnergyFallbacks(), L"zero P11 early-return fallbacks permitted");
				std::sort(ms.begin(), ms.end());
				const double medianMs = ms[ms.size() / 2];
				Assert::IsTrue(std::isfinite(medianMs) && medianMs > 0.0, L"TextureRestore median GPU time must be finite and positive");
				char text[160];
				snprintf(text, sizeof(text), "texture restore %dx%d: median %.3f ms (min %.3f, max %.3f) over %zu frames", s[0], s[1], medianMs, ms.front(), ms.back(), ms.size());
				Logger::WriteMessage(text);
			}
		}

		// W23-B3 M2#9 (15c C3b): TextureRestore acquires shared P11 band energies (re_s2/re_s4) through SkeletonMemo,
		// increments P11EnergyHits with zero fallbacks; absent/unregistered memo increments P11EnergyFallbacks with a
		// visible reason; poisoning P11 energies shifts TextureRestore output on the exact same input (proving live consumption).
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreAcquiresP11BandEnergiesWithVisibleFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreAcquiresP11BandEnergiesWithVisibleFallback)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};
			struct ModGuard
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ModGuard(pl_gpu g) : gpu(g) {}
				~ModGuard() { mod.Release(gpu); }
				ModGuard(const ModGuard&) = delete;
				ModGuard& operator=(const ModGuard&) = delete;
			};
			struct MemoGpuGuard
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				explicit MemoGpuGuard(pl_gpu g) : ownerDev(g) {}
				~MemoGpuGuard() { memo.ReleaseGpuSpots(); ownerDev.Release(); }
				MemoGpuGuard(const MemoGpuGuard&) = delete;
				MemoGpuGuard& operator=(const MemoGpuGuard&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();

			std::mt19937 rng(409u);
			const Image scene = Scene(kW, kH, rng);
			const Image in0 = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 4.0));
			const Image in1 = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 28.0));
			TexGuard tex0(gpu, UploadLuma(gpu, in0));
			TexGuard tex1(gpu, UploadLuma(gpu, in1));
			Assert::IsTrue(tex0.tex != nullptr && tex1.tex != nullptr);

			const int p11B = RegionEvidence::BlockSizeFor(kH);
			const RegionEvidence::Grid g = RegionEvidence::MakeGrid(kW, kH, p11B);
			const size_t nb = g.Count();

			auto makeP11Tex = [&](const Image& img, std::vector<float>& s2Buf, std::vector<float>& s4Buf) {
				GrainSplit::Plane pl(kW, kH);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
						pl.at(x, y) = img.at(x, y);
				const GrainSplit::Split sp = GrainSplit::Compute(pl, TextureRestore::Scale(kH), p11B, GrainSplit::Params());
				s2Buf.assign(nb * 4u, 0.0f);
				s4Buf.assign(nb * 4u, 0.0f);
				for (size_t i = 0; i < nb; ++i)
				{
					s2Buf[i * 4 + 0] = static_cast<float>(sp.e1[i]);
					s2Buf[i * 4 + 1] = static_cast<float>(sp.e2[i]);
					s2Buf[i * 4 + 2] = static_cast<float>(sp.e3[i]);
					s4Buf[i * 4 + 0] = 1.0f;
					s4Buf[i * 4 + 2] = 1.0f;
					s4Buf[i * 4 + 3] = static_cast<float>(sp.N[i]);
				}
			};
			auto uploadRgba = [&](const std::vector<float>& data) {
				pl_tex_params tp{};
				tp.w = g.gw; tp.h = g.gh; tp.format = pl_find_named_fmt(gpu, "rgba32f"); tp.sampleable = true; tp.initial_data = data.data();
				return pl_tex_create(gpu, &tp);
			};

			std::vector<float> s20, s40, s21, s41;
			makeP11Tex(in0, s20, s40);
			makeP11Tex(in1, s21, s41);
			TexGuard s2Tex0(gpu, uploadRgba(s20)), s4Tex0(gpu, uploadRgba(s40));
			TexGuard s2Tex1(gpu, uploadRgba(s21)), s4Tex1(gpu, uploadRgba(s41));
			// Negative-control poisoned P11: reversed energy drop (frame 1 tiny, frame 2 huge, N=0) suppresses restoration gain.
			std::vector<float> pS20(nb * 4u, 0.0f), pS21(nb * 4u, 0.0f), pS4(nb * 4u, 0.0f);
			for (size_t i = 0; i < nb; ++i)
			{
				pS20[i * 4 + 0] = 0.01f; pS20[i * 4 + 1] = 0.01f; pS20[i * 4 + 2] = 0.01f;
				pS21[i * 4 + 0] = 2000.0f; pS21[i * 4 + 1] = 2000.0f; pS21[i * 4 + 2] = 500.0f;
				pS4[i * 4 + 0] = 1.0f; pS4[i * 4 + 2] = 1.0f; pS4[i * 4 + 3] = 0.0f;
			}
			TexGuard ps2Tex0(gpu, uploadRgba(pS20)), ps2Tex1(gpu, uploadRgba(pS21)), ps4Tex(gpu, uploadRgba(pS4));
			Assert::IsTrue(s2Tex0.tex && s4Tex0.tex && s2Tex1.tex && s4Tex1.tex && ps2Tex0.tex && ps2Tex1.tex && ps4Tex.tex);
			struct P11BandsGuard
			{
				const void* s2 = nullptr;
				explicit P11BandsGuard(const void* p) : s2(p) { if (s2) VpLaneProducts::RecordP11SlotBandsForTest(s2, true); }
				~P11BandsGuard() { if (s2) VpLaneProducts::ForgetP11SlotBandsForTest(s2); }
				P11BandsGuard(const P11BandsGuard&) = delete;
				P11BandsGuard& operator=(const P11BandsGuard&) = delete;
			};
			P11BandsGuard bg0(s2Tex0.tex), bg1(s2Tex1.tex), pbg0(ps2Tex0.tex), pbg1(ps2Tex1.tex);

			int hostTag = 0;
			auto initMemo = [&](MemoGpuGuard& mg, pl_tex a2, pl_tex a4, pl_tex b2, pl_tex b4) {
				mg.memo.SetHost(&hostTag);
				mg.memo.SetRenderThread(std::this_thread::get_id());
				mg.memo.SetGpuDispatcherPresent(true);
				mg.memo.SetGpuBudget(true, uint64_t(1) << 28);
				mg.memo.SetGpuDevice(&mg.ownerDev);
				VpSkeleton::OwnerFill fill;
				fill.view = true;
				fill.frameScoped = true;
				fill.fill = [a2, a4, b2, b4, g](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					if (req.seq != 501u && req.seq != 502u) return false;
					pl_tex s2 = (req.seq == 501u) ? a2 : b2;
					pl_tex s4 = (req.seq == 501u) ? a4 : b4;
					out.gpu.resource = const_cast<void*>(static_cast<const void*>(s2));
					out.gpu.view = const_cast<void*>(static_cast<const void*>(s4));
					out.gpu.width = uint32_t(g.gw);
					out.gpu.height = uint32_t(g.gh);
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(mg.memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(fill)) == Reg::Registered);
			};

			MemoGpuGuard p11Memo(gpu), poisonMemo(gpu);
			initMemo(p11Memo, s2Tex0.tex, s4Tex0.tex, s2Tex1.tex, s4Tex1.tex);
			initMemo(poisonMemo, ps2Tex0.tex, ps4Tex.tex, ps2Tex1.tex, ps4Tex.tex);
			VpSkeleton::SkeletonMemo unregMemo;

			ModGuard modP11(gpu), modNull(gpu), modUnreg(gpu), modPoison(gpu);
			pl_tex inputs[2] = { tex0.tex, tex1.tex };
			pl_frame outP11{}, outNull{}, outUnreg{}, outPoison{};
			for (int k = 0; k < 2; ++k)
			{
				TextureRestore::Params p = Frame(501u + static_cast<uint64_t>(k));
				p.sceneReader = &NoCutReader;
				p.memo = &p11Memo.memo;
				Assert::IsTrue(modP11.mod.Apply(gpu, dev.dispatch, LumaFrame(inputs[k]), p, outP11), Wide(modP11.mod.LastError()).c_str());

				TextureRestore::Params pn = p; pn.memo = nullptr;
				Assert::IsTrue(modNull.mod.Apply(gpu, dev.dispatch, LumaFrame(inputs[k]), pn, outNull), Wide(modNull.mod.LastError()).c_str());

				TextureRestore::Params pu = p; pu.memo = &unregMemo;
				Assert::IsTrue(modUnreg.mod.Apply(gpu, dev.dispatch, LumaFrame(inputs[k]), pu, outUnreg), Wide(modUnreg.mod.LastError()).c_str());

				TextureRestore::Params pp = p; pp.memo = &poisonMemo.memo;
				Assert::IsTrue(modPoison.mod.Apply(gpu, dev.dispatch, LumaFrame(inputs[k]), pp, outPoison), Wide(modPoison.mod.LastError()).c_str());
			}

			Assert::AreEqual(2ull, modP11.mod.P11EnergyHits(), L"TR hit P11 on both frames");
			Assert::AreEqual(0ull, modP11.mod.P11EnergyFallbacks(), L"TR had zero P11 fallbacks when memo provided P11");
			Assert::IsTrue(modP11.mod.LastP11EnergyFallback().empty(), L"no fallback reason on P11 hit");

			Assert::AreEqual(0ull, modNull.mod.P11EnergyHits(), L"memo=nullptr has zero P11 hits");
			Assert::AreEqual(2ull, modNull.mod.P11EnergyFallbacks(), L"memo=nullptr increments P11EnergyFallbacks");
			Assert::IsFalse(modNull.mod.LastP11EnergyFallback().empty(), L"memo=nullptr records visible fallback reason");

			Assert::AreEqual(0ull, modUnreg.mod.P11EnergyHits(), L"unregistered memo has zero P11 hits");
			Assert::AreEqual(2ull, modUnreg.mod.P11EnergyFallbacks(), L"unregistered memo increments P11EnergyFallbacks");
			Assert::IsFalse(modUnreg.mod.LastP11EnergyFallback().empty(), L"unregistered memo records visible fallback reason");

			Assert::AreEqual(2ull, modPoison.mod.P11EnergyHits(), L"poisoned memo still hit P11");
			const Image imgP11 = Download(gpu, outP11.planes[0].texture);
			const Image imgNull = Download(gpu, outNull.planes[0].texture);
			const Image imgUnreg = Download(gpu, outUnreg.planes[0].texture);
			const Image imgPoison = Download(gpu, outPoison.planes[0].texture);
			const double boostVsIn = MaxAbsDiff(imgP11, in1);
			const double nullBoostVsIn = MaxAbsDiff(imgNull, in1);
			const double unregBoostVsIn = MaxAbsDiff(imgUnreg, in1);
			const double nullDelta = MaxAbsDiff(imgP11, imgNull);
			const double poisonDelta = MaxAbsDiff(imgP11, imgPoison);
			Assert::IsTrue(boostVsIn > 0.5, L"non-vacuous: TR with real P11 actively restores the coarse B-frame");
			// W4-4 (U1 cleanup): retired private GRAIN_BODY estimator; memo=nullptr and unregistered memo hold neutral unit gain (1, 1, 1, 0) visibly.
			Assert::IsTrue(nullBoostVsIn <= 0.05 && unregBoostVsIn <= 0.05 && imgNull.v == imgUnreg.v,
				L"W4-4 U1: memo=nullptr and unregistered memo emit neutral unit-gain fallback without private GRAIN_BODY boost");
			Assert::IsTrue(nullDelta > 0.5,
				L"non-vacuous: real P11 restoration separates by > 0.5 codes from neutral unit-gain fallback on the exact same input");
			Assert::IsTrue(poisonDelta > 0.5, L"negative control: poisoned P11 re_s2/re_s4 shifts TR output on the exact same frame");
		}

		// W23-B3 M2#12 / HIGH #3: end-to-end TextureRestore::Module::Apply exercises vector-veto with trusted P7
		// (Reason::Ok, confidence 0.85) on a pan-cut scene verdict: the veto is set explicitly (params.vectorVeto=true; the
		// module default is false and the planner sets it) and suppresses the restart (SceneVectorVetoes() >= 1, keeps
		// references); negative control params.vectorVeto=false restarts.
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreGpuVectorVetoSuppressesPanCutRestart)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreGpuVectorVetoSuppressesPanCutRestart)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};
			struct ModGuard
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ModGuard(pl_gpu g) : gpu(g) {}
				~ModGuard() { mod.Release(gpu); }
				ModGuard(const ModGuard&) = delete;
				ModGuard& operator=(const ModGuard&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();

			std::mt19937 rng(609u);
			const Image scene = Scene(kW, kH, rng);
			const Image in0 = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 4.0));
			const Image in1 = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 28.0));
			TexGuard tex0(gpu, UploadLuma(gpu, in0));
			TexGuard tex1(gpu, UploadLuma(gpu, in1));
			Assert::IsTrue(tex0.tex != nullptr && tex1.tex != nullptr);

			P11MemoRig memoP7Rig(gpu);
			memoP7Rig.Offer(601u, in0);
			memoP7Rig.Offer(602u, in1);
			VpSkeleton::SkeletonMemo& memoP7 = memoP7Rig.memo;
			CameraModel::CameraMotion cam;
			cam.seq = 602u; cam.pairFrom = 601u; cam.pairTo = 602u;
			cam.pairSeconds = 1.0 / 24.0;
			cam.valid = true;
			cam.reason = CameraModel::Reason::Ok;
			cam.confidence = 0.85;
			cam.params.type = CameraModel::ModelType::Translation;
			cam.params.h[2] = 12.0; cam.params.h[5] = 0.0;
			cam.picture.left = 0; cam.picture.top = 0; cam.picture.right = kW; cam.picture.bottom = kH;
			VpSkeleton::OwnerFill p7Fill;
			p7Fill.renderThreadOnly = false;
			p7Fill.fill = [cam](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
				if (req.seq != 602u) return false;
				uint8_t buf[CameraLink::kRecordPodMaxBytes]{};
				const size_t n = CameraLink::EncodeRecordPod(cam, buf, sizeof(buf));
				if (n == 0u) return false;
				out.bytes.assign(buf, buf + n);
				return true;
			};
			Assert::IsTrue(memoP7.RegisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), std::move(p7Fill)) == Reg::Registered);

			VpDetailRestore::SceneReaderFn panCutReader = [](uint64_t seq, FrameAnalysis::Scene& sc) -> bool {
				sc = FrameAnalysis::Scene();
				if (seq == 602u)
				{
					sc.cut = true;
					sc.confirmed = true;
					sc.cutStrength = 1.0f;
				}
				return true;
			};

			ModGuard modVeto(gpu), modNoVeto(gpu);
			pl_tex inputs[2] = { tex0.tex, tex1.tex };
			pl_frame outVeto{}, outNoVeto{};
			Assert::IsFalse(TextureRestore::Params().vectorVeto, L"W23-IR-H2: TextureRestore::Params::vectorVeto defaults false");
			for (int k = 0; k < 2; ++k)
			{
				TextureRestore::Params pVeto = Frame(601u + static_cast<uint64_t>(k));
				pVeto.vectorVeto = true;
				pVeto.sceneReader = panCutReader;
				pVeto.memo = &memoP7;
				Assert::IsTrue(modVeto.mod.Apply(gpu, dev.dispatch, LumaFrame(inputs[k]), pVeto, outVeto), Wide(modVeto.mod.LastError()).c_str());

				TextureRestore::Params pNoVeto = pVeto;
				pNoVeto.vectorVeto = false;
				Assert::IsTrue(modNoVeto.mod.Apply(gpu, dev.dispatch, LumaFrame(inputs[k]), pNoVeto, outNoVeto), Wide(modNoVeto.mod.LastError()).c_str());
			}

			// RP-19 (AUDIT-3-8-A §5 granted): confirmed scene cut is not vetoed; restart stays, vectorVetoed false, history 0.
			Assert::AreEqual(0ull, modVeto.mod.SceneVectorVetoes(),
				L"RP-19: vectorVeto no longer vetoes a confirmed scene cut");
			Assert::AreEqual(0.0f, modVeto.mod.LastHistoryKeep(), 1e-6f, L"RP-19: confirmed cut restarts references to 0");
			Assert::AreEqual(0ull, modNoVeto.mod.SceneVectorVetoes(), L"negative control: vectorVeto=false does NOT veto cut restart");
			Assert::AreEqual(0.0f, modNoVeto.mod.LastHistoryKeep(), 1e-6f, L"negative control: unvetoed cut restarts references");

			const Image imgVeto = Download(gpu, outVeto.planes[0].texture);
			const Image imgNoVeto = Download(gpu, outNoVeto.planes[0].texture);
			Assert::IsTrue(MaxAbsDiff(imgVeto, imgNoVeto) < 1e-3, L"RP-19: both paths take the confirmed cut restart identically");
		}

		// W23-C2-S4-H1 (bff541a87): TextureRestore::Apply declines stage-0 P11 band textures BOTH when
		// (a) upstreamModified == true ("input plane modified by upstream entrance stage (pipelineStage > 0)"), and
		// (b) params.picture crops letterbox/pillarbox borders ("cropped active-picture border (P11 spans frame rect)"),
		// while same-input uncropped stage-0 negative control hits P11 cleanly.
		// P6-TR-TESTS (S03 N9, ruling OD-23 = prepair-spec.md E1 + RULINGS Q1): Apply's last argument now means "geometry
		// changed (rebased)" only; deband / pulse are params.upstreamProcessed / params.pulseRan. The source P11 is computed
		// on the unprocessed plane and the split-mode deband passes the high band, so after DEBAND texture restore acts on the
		// source products (section 2b). The superseded pin was "post-deband / post-pulse -> decline". Pulse -> yield is
		// prepair's R-E1-c (TextureRestorePRepairTests), not repeated here.
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreGpuDeclinesP11OnUpstreamModifiedAndCroppedActivePicture)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreGpuDeclinesP11OnUpstreamModifiedAndCroppedActivePicture)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};
			struct ModGuard
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ModGuard(pl_gpu g) : gpu(g) {}
				~ModGuard() { mod.Release(gpu); }
				ModGuard(const ModGuard&) = delete;
				ModGuard& operator=(const ModGuard&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();

			const int W = kW, H = kH;
			// S6-M2 / Pod A L3 / S1 T-B2: run a realistic 2-frame coded I -> B sequence (seq 701 Dctq(4.0) -> seq 702 Dctq(24.0))
			// with NoCutReader attached so Frame 2 retains mid-band structure without tripping kMidLossLo / allow2 tile restart
			// and genuinely restores detail (g > 1.0), while memo holds poisoned stage-0 P11 (p11S2 = 50000 code^2) that
			// suppresses restoration if consumed without declining!
			std::mt19937 rng(709u);
			const Image scene = Scene(W, H, rng, 18.0);
			const Image sharpImg = Quantised(Dctq(Sum(scene, Grain(W, H, 1.5 * kCode8, false, rng)), 4.0));
			const Image coarseImg = Quantised(Dctq(Sum(scene, Grain(W, H, 1.5 * kCode8, false, rng)), 24.0));
			TexGuard sharpTex(gpu, UploadLuma(gpu, sharpImg));
			TexGuard srcTex(gpu, UploadLuma(gpu, coarseImg));
			Assert::IsTrue(sharpTex.tex != nullptr && srcTex.tex != nullptr);

			auto frameNoCut = [](uint64_t seq) {
				TextureRestore::Params p = Frame(seq);
				p.sceneReader = &NoCutReader;
				return p;
			};

			const int p11B = RegionEvidence::BlockSizeFor(H);
			const int p11W = (W + p11B - 1) / p11B, p11H = (H + p11B - 1) / p11B;
			const size_t nb = static_cast<size_t>(p11W) * static_cast<size_t>(p11H);
			// Frame 1 (701) carries real sharp I-frame P11 so live restoration references exist; Frame 2 (702) carries
			// poisoned stage-0 P11 with zeroed fine-band energy (e1 = 0) and suppressed grain (N = 6 << sharp N) while
			// keeping mid-band e2 above kMidLossHi so tiles do not self-restart and over-boost Frame 2 to cap=1.5 if consumed!
			GrainSplit::Plane sharpPl(W, H);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					sharpPl.at(x, y) = sharpImg.at(x, y);
			const GrainSplit::Split sharpSp = GrainSplit::Compute(sharpPl, TextureRestore::Scale(H), p11B, GrainSplit::Params());
			std::vector<float> sharpS2(nb * 4u, 0.0f), sharpS4(nb * 4u, 0.0f);
			for (size_t i = 0; i < nb; ++i)
			{
				sharpS2[i * 4u + 0u] = static_cast<float>(sharpSp.e1[i]);
				sharpS2[i * 4u + 1u] = static_cast<float>(sharpSp.e2[i]);
				sharpS2[i * 4u + 2u] = static_cast<float>(sharpSp.e3[i]);
				sharpS4[i * 4u + 0u] = 1.0f;
				sharpS4[i * 4u + 2u] = 1.0f;
				sharpS4[i * 4u + 3u] = static_cast<float>(sharpSp.N[i]);
			}
			std::vector<float> p11S2(nb * 4u, 0.0f);
			std::vector<float> p11S4(nb * 4u, 0.0f);
			for (size_t i = 0; i < nb; ++i)
			{
				p11S2[i * 4u + 0u] = 0.0f;
				p11S2[i * 4u + 1u] = static_cast<float>((std::max)(30.0, 0.72 * sharpSp.e2[i]));
				p11S2[i * 4u + 2u] = 0.0f;
				p11S4[i * 4u + 0u] = 1.0f;
				p11S4[i * 4u + 2u] = 1.0f;
				p11S4[i * 4u + 3u] = 0.0f; // zero grain floor so REF_BODY does not invoke soft-grain sN.y inflation on e1=0
			}
			pl_tex_params tp{};
			tp.w = p11W; tp.h = p11H; tp.format = pl_find_named_fmt(gpu, "rgba32f"); tp.sampleable = true;
			tp.initial_data = sharpS2.data();
			TexGuard sharpS2Tex(gpu, pl_tex_create(gpu, &tp));
			tp.initial_data = sharpS4.data();
			TexGuard sharpS4Tex(gpu, pl_tex_create(gpu, &tp));
			tp.initial_data = p11S2.data();
			TexGuard s2Tex(gpu, pl_tex_create(gpu, &tp));
			tp.initial_data = p11S4.data();
			TexGuard s4Tex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsTrue(sharpS2Tex.tex && sharpS4Tex.tex && s2Tex.tex && s4Tex.tex, L"P11 s2/s4 textures created");
			struct P11BandsGuard
			{
				const void* s2 = nullptr;
				explicit P11BandsGuard(const void* p) : s2(p) { if (s2) VpLaneProducts::RecordP11SlotBandsForTest(s2, true); }
				~P11BandsGuard() { if (s2) VpLaneProducts::ForgetP11SlotBandsForTest(s2); }
				P11BandsGuard(const P11BandsGuard&) = delete;
				P11BandsGuard& operator=(const P11BandsGuard&) = delete;
			};
			P11BandsGuard sharpBands(sharpS2Tex.tex), coarseBands(s2Tex.tex);

			struct MemoGpuGuard
			{
				Vpv::Skeleton::OwnerGpuDevice ownerDev;
				VpSkeleton::SkeletonMemo memo;
				explicit MemoGpuGuard(pl_gpu g) : ownerDev(g) {}
				~MemoGpuGuard() { memo.ReleaseGpuSpots(); ownerDev.Release(); }
				MemoGpuGuard(const MemoGpuGuard&) = delete;
				MemoGpuGuard& operator=(const MemoGpuGuard&) = delete;
			} mg(gpu);
			VpSkeleton::SkeletonMemo& memo = mg.memo;
			memo.SetHost(&memo);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 28);
			memo.SetGpuDevice(&mg.ownerDev);

			pl_tex sharpS2Ptr = sharpS2Tex.tex;
			pl_tex sharpS4Ptr = sharpS4Tex.tex;
			pl_tex s2Ptr = s2Tex.tex;
			pl_tex s4Ptr = s4Tex.tex;
			VpSkeleton::OwnerFill p11Fill;
			p11Fill.view = true;
			p11Fill.frameScoped = true;
			p11Fill.fill = [sharpS2Ptr, sharpS4Ptr, s2Ptr, s4Ptr, p11W, p11H](
				const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				pl_tex r2 = (req.seq % 2u == 1u) ? sharpS2Ptr : s2Ptr;
				pl_tex r4 = (req.seq % 2u == 1u) ? sharpS4Ptr : s4Ptr;
				out.gpu.resource = const_cast<void*>(static_cast<const void*>(r2));
				out.gpu.view = const_cast<void*>(static_cast<const void*>(r4));
				out.gpu.width = static_cast<uint32_t>(p11W);
				out.gpu.height = static_cast<uint32_t>(p11H);
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP11RegionBlockStats), std::move(p11Fill)) == Reg::Registered);

			const pl_rect2df cropRect{ 0.0f, 16.0f / static_cast<float>(H), 1.0f, static_cast<float>(H - 16) / static_cast<float>(H) };

			// 0. Neutral unit-gain fallback references (memo == nullptr under W4-4 U1) + real uncropped P11 non-vacuity check.
			Image imgNeutralRef(W, H), imgNeutralCropRef(W, H);
			{
				P11MemoRig realRig(gpu);
				realRig.Offer(701u, sharpImg);
				realRig.Offer(702u, coarseImg);
				ModGuard modReal(gpu);
				TextureRestore::Params r1 = frameNoCut(701u), r2 = frameNoCut(702u);
				r1.memo = r2.memo = &realRig.memo;
				pl_frame o1{}, o2{};
				Assert::IsTrue(modReal.mod.Apply(gpu, dev.dispatch, LumaFrame(sharpTex.tex), r1, o1, false), Wide(modReal.mod.LastError()).c_str());
				Assert::IsTrue(modReal.mod.Apply(gpu, dev.dispatch, LumaFrame(srcTex.tex), r2, o2, false), Wide(modReal.mod.LastError()).c_str());
				Assert::IsTrue(MaxAbsDiff(Download(gpu, o2.planes[0].texture), coarseImg) > 1.0,
					L"precondition: 2-frame sharp->coarse TR with real P11 restores >1.0 code on Frame 2");
			}
			{
				ModGuard modRef(gpu);
				pl_frame out1{}, out2{};
				Assert::IsTrue(modRef.mod.Apply(gpu, dev.dispatch, LumaFrame(sharpTex.tex), frameNoCut(701u), out1, false),
					Wide(modRef.mod.LastError()).c_str());
				Assert::IsTrue(modRef.mod.Apply(gpu, dev.dispatch, LumaFrame(srcTex.tex), frameNoCut(702u), out2, false),
					Wide(modRef.mod.LastError()).c_str());
				imgNeutralRef = Download(gpu, out2.planes[0].texture);
				Assert::IsTrue(MaxAbsDiff(imgNeutralRef, coarseImg) <= 0.05,
					L"W4-4 U1 precondition: memo=nullptr holds neutral unit gain");
			}
			{
				ModGuard modCropRef(gpu);
				TextureRestore::Params p1 = frameNoCut(701u), p2 = frameNoCut(702u);
				p1.picture = cropRect;
				p2.picture = cropRect;
				pl_frame out1{}, out2{};
				Assert::IsTrue(modCropRef.mod.Apply(gpu, dev.dispatch, LumaFrame(sharpTex.tex), p1, out1, false),
					Wide(modCropRef.mod.LastError()).c_str());
				Assert::IsTrue(modCropRef.mod.Apply(gpu, dev.dispatch, LumaFrame(srcTex.tex), p2, out2, false),
					Wide(modCropRef.mod.LastError()).c_str());
				imgNeutralCropRef = Download(gpu, out2.planes[0].texture);
				Assert::IsTrue(MaxAbsDiff(imgNeutralCropRef, coarseImg) <= 0.05,
					L"W4-4 U1 precondition: cropped memo=nullptr holds neutral unit gain");
			}

			// 1. Same-input negative control (uncropped, upstreamModified == false): builds live Frame-1 reference from memo (701)
			//    and consumes poisoned stage-0 P11 on Frame 2 (702), falsely over-boosting output (> 1.5 codes vs neutral)!
			Image imgHit(W, H);
			{
				ModGuard modHit(gpu);
				pl_frame out1{}, out2{};
				TextureRestore::Params p1 = frameNoCut(701u), p2 = frameNoCut(702u);
				p1.memo = p2.memo = &memo;
				Assert::IsTrue(modHit.mod.Apply(gpu, dev.dispatch, LumaFrame(sharpTex.tex), p1, out1, /*upstreamModified=*/false),
					Wide(modHit.mod.LastError()).c_str());
				Assert::IsTrue(modHit.mod.Apply(gpu, dev.dispatch, LumaFrame(srcTex.tex), p2, out2, /*upstreamModified=*/false),
					Wide(modHit.mod.LastError()).c_str());
				Assert::AreEqual(2ull, modHit.mod.P11EnergyHits(), L"negative control: uncropped stage-0 TR hits shared P11 on both frames");
				Assert::AreEqual(0ull, modHit.mod.P11EnergyFallbacks(), L"negative control: zero P11 fallbacks on uncropped stage-0");
				imgHit = Download(gpu, out2.planes[0].texture);
				Assert::IsTrue(MaxAbsDiff(imgHit, imgNeutralRef) > 1.5,
					L"negative control: consuming poisoned stage-0 P11 on Frame 2 visibly corrupts output (>1.5 codes vs neutral)");
				memo.OnSeal(p1.sequence);
				memo.OnSeal(p2.sequence);
			}

			// 2. upstreamModified == true (E1: the plane's GEOMETRY changed, i.e. rebased; formerly "post-deband / post-pulse
			//    stage > 0"): even after Frame 1 built live references on stage 0, Frame 2 with upstreamModified=true declines the
			//    stage-0 P11 (it does not span the changed geometry) visibly and holds safe neutral unit gain.
			{
				ModGuard modUp(gpu);
				pl_frame out1{}, out2{};
				TextureRestore::Params p1 = frameNoCut(711u), p2 = frameNoCut(712u);
				p1.memo = p2.memo = &memo;
				Assert::IsTrue(modUp.mod.Apply(gpu, dev.dispatch, LumaFrame(sharpTex.tex), p1, out1, /*upstreamModified=*/false),
					Wide(modUp.mod.LastError()).c_str());
				Assert::AreEqual(1ull, modUp.mod.P11EnergyHits(), L"Frame 1 stage-0 builds live reference");
				Assert::AreEqual(0ull, modUp.mod.P11EnergyFallbacks(), L"Frame 1 stage-0 has zero fallbacks");
				Assert::IsTrue(modUp.mod.Apply(gpu, dev.dispatch, LumaFrame(srcTex.tex), p2, out2, /*upstreamModified=*/true),
					Wide(modUp.mod.LastError()).c_str());
				Assert::AreEqual(1ull, modUp.mod.P11EnergyHits(), L"S4-H1: upstreamModified=true must NOT hit stage-0 P11 on Frame 2");
				Assert::AreEqual(1ull, modUp.mod.P11EnergyFallbacks(),
					L"S4-H1: Frame 2 upstreamModified=true increments P11EnergyFallbacks by +1");
				Assert::AreEqual(std::string("input plane modified by upstream entrance stage (pipelineStage > 0)"),
					modUp.mod.LastP11EnergyFallback(), L"S4-H1: exact upstreamModified P11 decline reason");
				const Image imgUp = Download(gpu, out2.planes[0].texture);
				Assert::AreEqual(0.0, MaxAbsDiff(imgUp, imgNeutralRef), 1e-3,
					L"W4-4 U1 + S4-H1: upstreamModified=true declines stage-0 P11 and holds exact neutral unit gain");
				Assert::IsTrue(MaxAbsDiff(imgUp, imgHit) > 1.5,
					L"S6-M2: upstreamModified=true separates by >1.5 codes from poisoned P11 negative control");
				memo.OnSeal(p1.sequence);
				memo.OnSeal(p2.sequence);
			}

			// 2b. P6-TR-TESTS (OD-23 = prepair-spec.md E1): DEBAND ran on Frame 2 (params.upstreamProcessed = true, geometry
			//     unchanged: last argument false). The stage-0 P11 is the source product of this sequence, so texture restore
			//     acquires it exactly as section 1 does. upstreamProcessed only gates acquisition (and the local split), so with
			//     the same pixels, history and products the output is section 1's imgHit BIT FOR BIT (same-device determinism).
			//     Negative control (production): the c9a7edae8 early exit (result = source, a P11 fallback) gives the input,
			//     which is section 2's neutral picture, > 1.5 codes from imgHit (asserted there on the same frames).
			//     RED at c9a7edae8 (early exit: hits 1, fallbacks 1, output = input); also needs E1's LocalSplitRuns /
			//     LastYieldedToPulse / PulseYields to compile. GREEN when P-REPAIR blue E1 lands.
			{
				ModGuard modDeb(gpu);
				pl_frame out1{}, out2{};
				TextureRestore::Params p1 = frameNoCut(731u), p2 = frameNoCut(732u);
				p1.memo = p2.memo = &memo;
				p2.upstreamProcessed = true;
				Assert::IsTrue(modDeb.mod.Apply(gpu, dev.dispatch, LumaFrame(sharpTex.tex), p1, out1, /*rebased=*/false),
					Wide(modDeb.mod.LastError()).c_str());
				Assert::IsTrue(modDeb.mod.Apply(gpu, dev.dispatch, LumaFrame(srcTex.tex), p2, out2, /*rebased=*/false),
					Wide(modDeb.mod.LastError()).c_str());
				Assert::AreEqual(2ull, modDeb.mod.P11EnergyHits(), L"E1: after deband the source P11 is acquired on Frame 2");
				Assert::AreEqual(0ull, modDeb.mod.P11EnergyFallbacks(), L"E1: after deband no fallback is counted");
				Assert::IsTrue(modDeb.mod.LastP11EnergyFallback().empty(), L"E1: after deband no fallback reason");
				Assert::AreEqual(0ull, modDeb.mod.LocalSplitRuns(), L"E1: no on-plane split on a processed plane");
				Assert::IsFalse(modDeb.mod.LastYieldedToPulse(), L"E1: deband is not a pulse yield");
				Assert::AreEqual(0ull, modDeb.mod.PulseYields(), L"E1: no pulse yield counted");
				const Image imgDeb = Download(gpu, out2.planes[0].texture);
				Assert::IsTrue(imgDeb.v == imgHit.v,
					L"E1: after deband texture restore equals the unprocessed run with the same source P11, bit for bit");
				memo.OnSeal(p1.sequence);
				memo.OnSeal(p2.sequence);
			}

			// 3. Cropped active-picture border (letterbox top=16, bottom=H-16 normalised): declines full-frame P11 visibly and holds neutral unit gain!
			//    (OD-24 = prepair-spec.md E3a: a cropped plane now asks for the P10 CROP variant; this memo has no P10 producer, so
			//    the neutral decline below is unchanged. TR has no P11 crop variant: E3b adds them for deband / pulse only.)
			{
				ModGuard modCrop(gpu);
				TextureRestore::Params p1 = frameNoCut(721u), p2 = frameNoCut(722u);
				p1.picture = cropRect;
				p2.picture = cropRect;
				p1.memo = p2.memo = &memo;
				pl_frame out1{}, out2{};
				Assert::IsTrue(modCrop.mod.Apply(gpu, dev.dispatch, LumaFrame(sharpTex.tex), p1, out1, /*upstreamModified=*/false),
					Wide(modCrop.mod.LastError()).c_str());
				Assert::AreEqual(1ull, modCrop.mod.P11EnergyFallbacks(), L"cropped Frame 1 counts 1 P11 fallback");
				Assert::IsTrue(modCrop.mod.Apply(gpu, dev.dispatch, LumaFrame(srcTex.tex), p2, out2, /*upstreamModified=*/false),
					Wide(modCrop.mod.LastError()).c_str());
				Assert::AreEqual(0ull, modCrop.mod.P11EnergyHits(), L"S4-H1: cropped active picture must NOT use uncropped P11");
				Assert::AreEqual(2ull, modCrop.mod.P11EnergyFallbacks(),
					L"S4-H1: 2-frame cropped active picture cumulative P11EnergyFallbacks == 2");
				Assert::AreEqual(std::string("cropped active-picture border (P11 spans frame rect)"),
					modCrop.mod.LastP11EnergyFallback(), L"S4-H1: exact cropped-border P11 decline reason");
				const Image imgCrop = Download(gpu, out2.planes[0].texture);
				Assert::AreEqual(0.0, MaxAbsDiff(imgCrop, imgNeutralCropRef), 1e-3,
					L"W4-4 U1 + S4-H1: cropped active-picture declines full-frame P11 and holds exact neutral unit gain");
				Assert::IsTrue(MaxAbsDiff(imgCrop, imgHit) > 1.5,
					L"S6-M2: cropped active-picture separates by >1.5 codes from poisoned P11 negative control");
				memo.OnSeal(p1.sequence);
				memo.OnSeal(p2.sequence);
			}
		}

		// W4-4 Red-Team (U1 retirement): bit-exact output when P11 re_s4 is present vs visible neutral unit-gain fallback
		// (p11EnergyFallbacks > 0) when P11 is absent (memo == nullptr, unregistered memo, or re_s4 missing), paired with
		// same-input active P11 restoration as the non-vacuous control.
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreP11ReS4BitExactAndAbsentNeutralFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreP11ReS4BitExactAndAbsentNeutralFallback)
		{
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};
			struct ModGuard
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ModGuard(pl_gpu g) : gpu(g) {}
				~ModGuard() { mod.Release(gpu); }
				ModGuard(const ModGuard&) = delete;
				ModGuard& operator=(const ModGuard&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			std::mt19937 rng(881u);
			const Image scene = Scene(kW, kH, rng, 18.0);
			const Image in0 = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 4.0));
			const Image in1 = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 26.0));
			TexGuard tex0(gpu, UploadLuma(gpu, in0));
			TexGuard tex1(gpu, UploadLuma(gpu, in1));
			Assert::IsTrue(tex0.tex && tex1.tex, L"source textures uploaded");

			P11MemoRig fullRig1(gpu), fullRig2(gpu), s2OnlyRig(gpu);
			fullRig1.Offer(801u, in0, true);
			fullRig1.Offer(802u, in1, true);
			fullRig2.Offer(801u, in0, true);
			fullRig2.Offer(802u, in1, true);
			s2OnlyRig.Offer(801u, in0, false);   // re_s4 == nullptr
			s2OnlyRig.Offer(802u, in1, false);

			P11CpuModel cpuRef;
			TextureRestore::Params cp0 = Frame(801u), cp1 = Frame(802u);
			cp0.sceneReader = cp1.sceneReader = &NoCutReader;
			(void)cpuRef.Frame(in0, cp0);
			const Image wantCpu = cpuRef.Frame(in1, cp1);

			auto runTwoFrames = [&](TextureRestore::Module& m, VpSkeleton::SkeletonMemo* memoPtr) -> Image {
				pl_frame o0{}, o1{};
				TextureRestore::Params p0 = cp0, p1 = cp1;
				p0.memo = p1.memo = memoPtr;
				Assert::IsTrue(m.Apply(gpu, dev.dispatch, LumaFrame(tex0.tex), p0, o0), Wide(m.LastError()).c_str());
				Assert::IsTrue(m.Apply(gpu, dev.dispatch, LumaFrame(tex1.tex), p1, o1), Wide(m.LastError()).c_str());
				return Download(gpu, o1.planes[0].texture);
			};

			ModGuard modFullA(gpu), modFullB(gpu), modNull(gpu), modS2Only(gpu);
			const Image outFullA = runTwoFrames(modFullA.mod, &fullRig1.memo);
			const Image outFullB = runTwoFrames(modFullB.mod, &fullRig2.memo);
			const Image outNull = runTwoFrames(modNull.mod, nullptr);
			const Image outS2Only = runTwoFrames(modS2Only.mod, &s2OnlyRig.memo);

			// 1. P11 re_s4 present: deterministic bit-exact GPU output, zero fallbacks, tight CPU parity, active >1.0 code restoration.
			Assert::IsTrue(outFullA.v == outFullB.v, L"W4-4: P11 re_s4 present output must be deterministic and bit-exact");
			Assert::AreEqual(2ull, modFullA.mod.P11EnergyHits(), L"P11 re_s4 present hits P11 on both frames");
			Assert::AreEqual(0ull, modFullA.mod.P11EnergyFallbacks(), L"P11 re_s4 present records zero fallbacks");
			Assert::IsTrue(modFullA.mod.LastP11EnergyFallback().empty(), L"P11 re_s4 present clears LastP11EnergyFallback");
			Assert::IsTrue(MaxAbsDiff(outFullA, wantCpu) <= 1.0, L"P11 re_s4 present matches P11CpuModel within 1.0 code");
			Assert::IsTrue(MaxAbsDiff(outFullA, in1) > 1.0,
				L"same-input non-vacuity control: P11 re_s4 present actively restores >1.0 code on coarse B-frame");

			// 2. P11 absent (memo=nullptr) and re_s4 absent (s2-only P11): visible p11EnergyFallbacks > 0 and neutral unit gain.
			Assert::AreEqual(0ull, modNull.mod.P11EnergyHits());
			Assert::AreEqual(2ull, modNull.mod.P11EnergyFallbacks(), L"absent P11 increments P11EnergyFallbacks");
			Assert::AreEqual(std::string("no skeleton memo bound"), modNull.mod.LastP11EnergyFallback());

			Assert::AreEqual(0ull, modS2Only.mod.P11EnergyHits(), L"missing re_s4 must be declined by TryAcquireP11Bands");
			Assert::AreEqual(2ull, modS2Only.mod.P11EnergyFallbacks(), L"missing re_s4 increments P11EnergyFallbacks");
			Assert::AreEqual(std::string("P11 re_s4 missing or grid mismatch (required for grain level N)"),
				modS2Only.mod.LastP11EnergyFallback());

			Assert::IsTrue(outNull.v == outS2Only.v,
				L"both absent-memo and missing-re_s4 fallbacks produce bit-identical neutral unit-gain output");
			Assert::IsTrue(MaxAbsDiff(outNull, in1) <= 0.05,
				L"neutral unit-gain fallback leaves input un-boosted (<= 0.05 code rounding)");
			Assert::IsTrue(MaxAbsDiff(outFullA, outNull) > 1.0,
				L"negative control: P11 re_s4 restoration diverges by >1.0 code from absent-P11 neutral fallback on the exact same input");
		}

		// Slice 4 BLOCKER-01 & HIGH-02: the early P11 gate takes 0 GPU passes (returns the source untouched) and rejects
		// unscaled P11 reuse when params.fieldScale != 1.0 (rebased frame).
		// P6-TR-TESTS (TR-4 = S03 N1): the old name claimed "preserves history", and its only frame-4 assert
		// (out4 != t1) held for ANY Apply that dispatches. Production does not keep history across the gap: frames 2
		// and 3 return before the sequence is recorded, so frame 4 (seq 1004 after 1001) takes the seq-gap restart
		// (TextureRestore.cpp restartAll: params.sequence != m.sequence + 1). What this test now proves:
		//   (a) frame 4 equals, bit for bit on readback, a FRESH module given the same input, P11 and params (no history);
		//   (b) control: a CONTIGUOUS module (1001 -> 1002, same frames) uses its history and differs from its own fresh
		//       control by > 1 code; it is also exactly the mutant "history kept across the gap" (frame 1 = in0 as the
		//       reference, frame in1 restored), so frame 4 must differ from it by > 1 code as well.
		// Bars: a restart REF pass ignores ref_old (restart -> r = cur), so every gain is clamped to 1 and the output is the
		// input up to the APPLY store rounding (<= 0.05 code: the neutral bar of TextureRestoreP11ReS4BitExact...). Two
		// modules running the same passes on the same inputs on one device are bit-identical (same determinism claim as
		// that test's outFullA == outFullB). "History used" must exceed one output code (10-bit LSB), 20x the neutral bar.
		BEGIN_TEST_METHOD_ATTRIBUTE(EarlyP11GateTakesZeroPassesRejectsScaledFrameAndRestartsAfterTheGap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EarlyP11GateTakesZeroPassesRejectsScaledFrameAndRestartsAfterTheGap)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(404u);
			const Image scene = Scene(kW, kH, rng, 18.0);
			const Image in0 = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 4.0));
			const Image in1 = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 26.0));

			P11MemoRig p11Rig(gpu);
			TexScopeGuard t0Guard(gpu, UploadLuma(gpu, in0));
			TexScopeGuard t1Guard(gpu, UploadLuma(gpu, in1));
			pl_tex t0 = t0Guard.tex;
			pl_tex t1 = t1Guard.tex;
			Assert::IsTrue(t0 != nullptr && t1 != nullptr);
			TextureRestore::Module mod;
			struct ModCleanup { pl_gpu g; TextureRestore::Module& m; ~ModCleanup() { m.Release(g); } } modCleanup{ gpu, mod };

			// Frame 1: prime temporal reference with valid P11.
			p11Rig.Offer(1001u, in0, true);
			TextureRestore::Params p = Frame(1001u, 2.0);
			p.sceneReader = &NoCutReader;
			p.memo = &p11Rig.memo;
			pl_frame out1{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, LumaFrame(t0), p, out1));
			Assert::AreEqual(1ull, mod.P11EnergyHits());

			// Frame 2: transient P11 miss (memo = nullptr) must early-gate with 0 passes (out2 == source).
			// (It records no sequence, so the next restored frame is a seq-gap restart: see frame 4.)
			TextureRestore::Params pMiss = Frame(1002u, 2.0);
			pMiss.sceneReader = &NoCutReader;
			pMiss.memo = nullptr;
			pl_frame src2 = LumaFrame(t1);
			pl_frame out2{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src2, pMiss, out2));
			Assert::IsTrue(out2.planes[0].texture == src2.planes[0].texture,
				L"BLOCKER-01: early P11 gate must return source untouched with 0 GPU passes");
			Assert::AreEqual(1ull, mod.P11EnergyFallbacks());
			Assert::AreEqual(std::string("no skeleton memo bound"), mod.LastP11EnergyFallback());

			// Frame 3: rebased/scaled frame (fieldScale = 0.5) must reject source-res P11 visibly (Slice 4 HIGH-02).
			p11Rig.Offer(1003u, in1, true);
			TextureRestore::Params pRebased = Frame(1003u, 2.0);
			pRebased.sceneReader = &NoCutReader;
			pRebased.memo = &p11Rig.memo;
			pRebased.fieldScale = 0.5;
			pRebased.fieldScaleX = 0.5;
			pl_frame src3 = LumaFrame(t1);
			pl_frame out3{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, src3, pRebased, out3));
			Assert::IsTrue(out3.planes[0].texture == src3.planes[0].texture,
				L"HIGH-02: rebased frame must decline unscaled P11 cleanly");
			Assert::AreEqual(2ull, mod.P11EnergyFallbacks());
			Assert::IsTrue(mod.LastP11EnergyFallback().find("rescaled") != std::string::npos);

			// Frame 4: valid P11 returns on the unscaled frame after the gap (1001 -> 1004): a seq-gap restart.
			p11Rig.Offer(1004u, in1, true);
			TextureRestore::Params pRestore = Frame(1004u, 2.0);
			pRestore.sceneReader = &NoCutReader;
			pRestore.memo = &p11Rig.memo;
			pl_frame out4{};
			Assert::IsTrue(mod.Apply(gpu, dev.dispatch, LumaFrame(t1), pRestore, out4), Wide(mod.LastError()).c_str());
			Assert::AreEqual(2ull, mod.P11EnergyHits());
			Assert::IsTrue(out4.planes[0].texture != t1, L"frame 4 dispatches (P11 hit, not the early gate)");
			const Image img4 = Download(gpu, out4.planes[0].texture);

			// (a) Fresh-module control: same input, same P11 (own rig, same Offer), same params, no history.
			P11MemoRig freshRig(gpu);
			freshRig.Offer(1004u, in1, true);
			TextureRestore::Module fresh4;
			struct Fresh4Cleanup { pl_gpu g; TextureRestore::Module& m; ~Fresh4Cleanup() { m.Release(g); } } fresh4Cleanup{ gpu, fresh4 };
			TextureRestore::Params pFresh4 = pRestore;
			pFresh4.memo = &freshRig.memo;
			pl_frame outFresh4{};
			Assert::IsTrue(fresh4.Apply(gpu, dev.dispatch, LumaFrame(t1), pFresh4, outFresh4), Wide(fresh4.LastError()).c_str());
			Assert::AreEqual(1ull, fresh4.P11EnergyHits(), L"fresh control hits P11 (it runs the same passes)");
			const Image imgFresh4 = Download(gpu, outFresh4.planes[0].texture);
			Assert::IsTrue(MaxAbsDiff(imgFresh4, in1) <= 0.05, L"fresh control: a history-free frame holds neutral gain (<= 0.05 code)");
			char msg[200];
			snprintf(msg, sizeof(msg), "frame 4 vs fresh control: max |diff| = %.4f code", MaxAbsDiff(img4, imgFresh4));
			Log(msg);
			Assert::IsTrue(img4.v == imgFresh4.v,
				Wide(std::string("TR-4: after the gap frame 4 restarts: bit-identical to a fresh module on readback; ") + msg).c_str());

			// (b) Contiguous control (history IS used): 1001 (in0) -> 1002 (in1) vs a fresh module on 1002 alone.
			P11MemoRig contigRig(gpu), fresh2Rig(gpu);
			contigRig.Offer(1001u, in0, true);
			contigRig.Offer(1002u, in1, true);
			fresh2Rig.Offer(1002u, in1, true);
			TextureRestore::Module contig, fresh2;
			struct ContigCleanup
			{
				pl_gpu g;
				TextureRestore::Module& a;
				TextureRestore::Module& b;
				~ContigCleanup() { a.Release(g); b.Release(g); }
			} contigCleanup{ gpu, contig, fresh2 };
			TextureRestore::Params c1 = Frame(1001u, 2.0), c2 = Frame(1002u, 2.0);
			c1.sceneReader = c2.sceneReader = &NoCutReader;
			c1.memo = c2.memo = &contigRig.memo;
			pl_frame oc1{}, oc2{};
			Assert::IsTrue(contig.Apply(gpu, dev.dispatch, LumaFrame(t0), c1, oc1), Wide(contig.LastError()).c_str());
			Assert::IsTrue(contig.Apply(gpu, dev.dispatch, LumaFrame(t1), c2, oc2), Wide(contig.LastError()).c_str());
			Assert::AreEqual(2ull, contig.P11EnergyHits(), L"contiguous control hits P11 on both frames");
			const Image imgContig = Download(gpu, oc2.planes[0].texture);
			TextureRestore::Params f2p = c2;
			f2p.memo = &fresh2Rig.memo;
			pl_frame of2{};
			Assert::IsTrue(fresh2.Apply(gpu, dev.dispatch, LumaFrame(t1), f2p, of2), Wide(fresh2.LastError()).c_str());
			const Image imgFresh2 = Download(gpu, of2.planes[0].texture);
			const double historyEffect = MaxAbsDiff(imgContig, imgFresh2);
			const double gapVsHistory = MaxAbsDiff(img4, imgContig);
			snprintf(msg, sizeof(msg), "contiguous vs its fresh control %.4f code; frame 4 vs contiguous %.4f code", historyEffect, gapVsHistory);
			Log(msg);
			Assert::IsTrue(historyEffect > 1.0,
				Wide(std::string("control: with contiguous sequences the history is used (> 1 code vs fresh); ") + msg).c_str());
			Assert::IsTrue(gapVsHistory > 1.0,
				Wide(std::string("control: frame 4 is not the history-kept output (mutant 'no restart on a gap' fails); ") + msg).c_str());
		}

		// B7 M-2 / RP-04 (REPAIR #33): TextureRestore actively restores letterbox/pillarbox cropped and
		// 0.5x rebased frames via active-picture P10 blocks while keeping bars bit-exact and free of
		// bar-edge halo across both Apply and ApplyForeign, paired with an uncropped negative control.
		// P6-TR-TESTS (OD-24 = prepair-spec.md E3a): with the P10 owner registered, the active-picture blocks are the owner's
		// P10 crop variant (no longer a private on-plane split); without a crop-serving producer (border-grain block below)
		// the visible on-plane split stays the fallback.
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreLeavesLetterboxAndPillarboxBarsAlone)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreLeavesLetterboxAndPillarboxBarsAlone)
		{
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};
			struct ModGuard
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ModGuard(pl_gpu g) : gpu(g) {}
				~ModGuard() { mod.Release(gpu); }
				ModGuard(const ModGuard&) = delete;
				ModGuard& operator=(const ModGuard&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int W = 256, H = 192;
			std::mt19937 rng(3304u);
			const Image scene = Scene(W, H, rng, 18.0);
			const Image sharpFull = Quantised(Dctq(Sum(scene, Grain(W, H, 1.5 * kCode8, false, rng)), 4.0));
			const Image coarseFull = Quantised(Dctq(Sum(scene, Grain(W, H, 1.5 * kCode8, false, rng)), 26.0));

			struct Case { const char* name; int x0, y0, x1, y1; double fieldScale; };
			const Case cases[] = {
				{ "letterbox", 0, 24, W, H - 24, 1.0 },
				{ "pillarbox", 32, 0, W - 32, H, 1.0 },
				{ "rebased-0.5x-letterbox", 0, 24, W, H - 24, 0.5 },
			};

			auto stampBars = [&](const Image& src, int x0, int y0, int x1, int y1, double barLevel) -> Image {
				Image out = src;
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
						if (x < x0 || x >= x1 || y < y0 || y >= y1)
							out.at(x, y) = barLevel;
				return out;
			};

			for (const Case& c : cases)
			{
				const pl_rect2df picRect{
					static_cast<float>(c.x0) / static_cast<float>(W),
					static_cast<float>(c.y0) / static_cast<float>(H),
					static_cast<float>(c.x1) / static_cast<float>(W),
					static_cast<float>(c.y1) / static_cast<float>(H)
				};

				auto runWithBarLevel = [&](double barLevel, bool useCropRect, Image& outMain, Image& outForeign, Image& srcCoarseBar) {
					const Image f0 = stampBars(sharpFull, c.x0, c.y0, c.x1, c.y1, barLevel);
					const Image f1 = stampBars(coarseFull, c.x0, c.y0, c.x1, c.y1, barLevel);
					srcCoarseBar = f1;
					TexGuard t0(gpu, UploadLuma(gpu, f0));
					TexGuard t1(gpu, UploadLuma(gpu, f1));
					Assert::IsTrue(t0.tex && t1.tex);

					// HIGH-NEW-01: bind a real AnalysisLane LaneSlotSource (LaneBound() == true) serving uncropped
					// full-frame kP10GrainSplit (matching LaneGpuGrainKernel.cpp) PLUS GrainSplit::Gpu::VariantOwner
					// over SourcePlanes with empty container crop (matching P5 hardcoded letterbox/pillarbox bars).
					const pl_frame pf0 = LumaFrame(t0.tex), pf1 = LumaFrame(t1.tex);
					const double cu = VpvGpu::CodeUnit(t0.tex, pf0.repr.bits, 10);
					const double laneScale = GrainSplit::Gpu::LumaSplitScaleForHeight(H);
					const int laneB = GrainSplit::Gpu::BlockFor(laneScale);
					const VpSkeleton::VariantKey laneKey = GrainSplit::Gpu::VariantFor(W, H, laneScale, 10);

					struct SplitGuard {
						pl_gpu g; GrainSplit::Gpu::Splitter s;
						explicit SplitGuard(pl_gpu gpuIn) : g(gpuIn) {}
						~SplitGuard() { s.Release(g); }
						SplitGuard(const SplitGuard&) = delete;
						SplitGuard& operator=(const SplitGuard&) = delete;
					};
					SplitGuard laneSplit0(gpu), laneSplit1(gpu);
					GrainSplit::Gpu::Options lopt0, lopt1;
					lopt0.seq = 2001u; lopt0.storage = GrainSplit::Storage::Compact;
					lopt1.seq = 2002u; lopt1.storage = GrainSplit::Storage::Compact;
					Assert::IsTrue(laneSplit0.s.Compute(gpu, dev.dispatch, t0.tex, 0, cu, laneScale, laneB, GrainSplit::DefaultParams(), lopt0));
					Assert::IsTrue(laneSplit1.s.Compute(gpu, dev.dispatch, t1.tex, 0, cu, laneScale, laneB, GrainSplit::DefaultParams(), lopt1));
					auto laneFrame0 = std::make_shared<GrainSplit::Gpu::Frame>(laneSplit0.s.Out());
					auto laneFrame1 = std::make_shared<GrainSplit::Gpu::Frame>(laneSplit1.s.Out());

					Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
					VpSkeleton::SkeletonMemo memo;
					GrainSplit::Gpu::VariantOwner grainOwner;
					int laneToken = 0, laneP10Reads = 0, fakeTexSetTag = 0x7011;
					struct MemoGuard {
						VpSkeleton::SkeletonMemo& m;
						Vpv::Skeleton::OwnerGpuDevice& d;
						const void* tok;
						~MemoGuard()
						{
							m.UnbindLane(tok);
							m.ReleaseGpuSpots();
							Vpv::Capture::SourcePlanes::Forget(&m);
							d.Release();
						}
					} memoGuard{ memo, ownerDev, &laneToken };

					memo.SetHost(&memo);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 28);
					memo.SetGpuDevice(&ownerDev);
					Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
						Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == VpSkeleton::SkeletonMemo::Registration::Registered);
					Assert::IsTrue(grainOwner.Register(memo, W, H) == VpSkeleton::SkeletonMemo::Registration::Registered);

					VpSkeleton::LaneSlotSource laneSrc;
					laneSrc.token = &laneToken;
					laneSrc.read = [laneFrame0, laneFrame1, &laneP10Reads, &fakeTexSetTag, W, H](
						VpSkeleton::ProductId id, uint64_t seq, VpSkeleton::AcquireForm form, VpSkeleton::LaneSlotSource::Read* out) -> VpSkeleton::LaneSlotSource::State {
						if (id != VpSkeleton::kP10GrainSplit || form != VpSkeleton::AcquireForm::Gpu)
							return VpSkeleton::LaneSlotSource::State::NotLaneProduct;
						std::shared_ptr<GrainSplit::Gpu::Frame> chosen = (seq == 2001u) ? laneFrame0 : (seq == 2002u ? laneFrame1 : nullptr);
						if (!chosen)
							return VpSkeleton::LaneSlotSource::State::Absent;
						++laneP10Reads;
						out->gpu.resource = static_cast<void*>(chosen.get());
						out->gpu.textureSet = &fakeTexSetTag;
						out->gpu.keepAlive = chosen;
						out->gpu.width = static_cast<uint32_t>(W);
						out->gpu.height = static_cast<uint32_t>(H);
						out->gpu.seq = seq;
						return VpSkeleton::LaneSlotSource::State::Present;
					};
					laneSrc.matchesVariant = [laneKey](VpSkeleton::ProductId id, VpSkeleton::VariantKey v) -> bool {
						return id == VpSkeleton::kP10GrainSplit && v == laneKey;
					};
					memo.BindLane(std::move(laneSrc), {});
					Assert::IsTrue(memo.LaneBound(), L"HIGH-NEW-01 precondition: AnalysisLane must be bound");

					auto offerSource = [&](uint64_t seq, pl_tex tx, const pl_frame& pf) {
						Vpv::Capture::SourcePlaneSet set;
						set.seq = seq;
						set.planes = 1;
						set.tex[0] = tx;
						set.components[0] = 1;
						set.rgb = false;
						set.repr = pf.repr;
						set.crop = {};   // P5 hardcoded bars: container renderImage.crop is empty
						set.origin = "texture_restore active-picture crop test";
						Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&memo, set));
					};

					ModGuard mod(gpu);
					TextureRestore::Params p0 = Frame(2001u, 2.0);
					TextureRestore::Params p1 = Frame(2002u, 2.0);
					p0.sceneReader = p1.sceneReader = &NoCutReader;
					p0.memo = p1.memo = &memo;
					p0.fieldScale = p0.fieldScaleX = c.fieldScale;
					p1.fieldScale = p1.fieldScaleX = c.fieldScale;
					if (useCropRect)
					{
						p0.picture = picRect;
						p1.picture = picRect;
					}
					pl_frame o0{}, o1{}, oForeign{};
					offerSource(2001u, t0.tex, pf0);
					Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, pf0, p0, o0), Wide(mod.mod.LastError()).c_str());
					offerSource(2002u, t1.tex, pf1);
					Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, pf1, p1, o1), Wide(mod.mod.LastError()).c_str());
					Assert::IsTrue(o1.planes[0].texture != t1.tex,
						Wide(std::string(c.name) + ": active restoration must produce a restored output plane").c_str());
					if (useCropRect)
					{
						// P6-TR-TESTS (S03 N9, ruling OD-24 = prepair-spec.md E3a): the superseded pin was "a cropped frame declines
						// every shared P10 and recomputes privately" (0 owner computes, 2 local-split fallbacks). Under E3a the
						// cropped plane asks the owner for the P10 CROP variant (key rect = the active picture); the lane's uncropped
						// slot never matches a crop key. Expected per frame: one owner compute (TR tries one scale first and stops
						// at the first fit; the owner serves any scale), one energy hit, no fallback, no on-plane split.
						// RED at c9a7edae8 (needs LocalSplitRuns; at runtime 0 computes, 0 hits, 2 fallbacks). GREEN with E3a.
						Assert::AreEqual(0, laneP10Reads,
							Wide(std::string(c.name) + ": HIGH-NEW-01 cropped frame must NOT acquire uncropped LaneSlot P10").c_str());
						Assert::AreEqual(uint64_t(2), grainOwner.Computes(),
							Wide(std::string(c.name) + ": E3a: the owner computes the P10 crop variant once per frame").c_str());
						Assert::AreEqual(2ull, mod.mod.P11EnergyHits(),
							Wide(std::string(c.name) + ": E3a: the shared P10 crop variant counts 2 energy hits").c_str());
						Assert::AreEqual(0ull, mod.mod.P11EnergyFallbacks(),
							Wide(std::string(c.name) + ": E3a: no fallback when the crop variant is served").c_str());
						Assert::AreEqual(0ull, mod.mod.LocalSplitRuns(),
							Wide(std::string(c.name) + ": E3a: no on-plane GrainSplit when the crop variant is served").c_str());
						Assert::IsTrue(mod.mod.LastP11EnergyFallback().empty(),
							Wide(std::string(c.name) + ": E3a: no fallback reason, got: " + mod.mod.LastP11EnergyFallback()).c_str());
					}
					else
					{
						Assert::AreEqual(2, laneP10Reads,
							Wide(std::string(c.name) + ": negative control uncropped frame genuinely acquires bound LaneSlot P10").c_str());
						Assert::AreEqual(2ull, mod.mod.P11EnergyHits(),
							Wide(std::string(c.name) + ": negative control uncropped frame counts 2 P10 energy hits").c_str());
					}
					outMain = Download(gpu, o1.planes[0].texture);

					// Exercise ApplyForeign on the exact same barred plane with identical active picture.
					Assert::IsTrue(mod.mod.ApplyForeign(gpu, dev.dispatch, pf1, p1, oForeign),
						Wide(mod.mod.LastError()).c_str());
					Assert::IsTrue(oForeign.planes[0].texture != t1.tex,
						Wide(std::string(c.name) + ": ApplyForeign produces restored output plane").c_str());
					outForeign = Download(gpu, oForeign.planes[0].texture);
				};

				Image mainBlack, foreignBlack, srcBlack;
				Image mainBright, foreignBright, srcBright;
				runWithBarLevel(64.0, true, mainBlack, foreignBlack, srcBlack);
				runWithBarLevel(512.0, true, mainBright, foreignBright, srcBright);

				double maxBarDiffMain = 0.0, maxBarDiffForeign = 0.0;
				double maxInteriorDependenceMain = 0.0, maxInteriorDependenceForeign = 0.0;
				double maxInteriorRestoreMain = 0.0, maxInteriorRestoreForeign = 0.0;
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const bool inside = (x >= c.x0 && x < c.x1 && y >= c.y0 && y < c.y1);
						if (!inside)
						{
							maxBarDiffMain = (std::max)(maxBarDiffMain, std::fabs(mainBlack.at(x, y) - srcBlack.at(x, y)));
							maxBarDiffMain = (std::max)(maxBarDiffMain, std::fabs(mainBright.at(x, y) - srcBright.at(x, y)));
							maxBarDiffForeign = (std::max)(maxBarDiffForeign, std::fabs(foreignBlack.at(x, y) - srcBlack.at(x, y)));
							maxBarDiffForeign = (std::max)(maxBarDiffForeign, std::fabs(foreignBright.at(x, y) - srcBright.at(x, y)));
						}
						else
						{
							maxInteriorDependenceMain = (std::max)(maxInteriorDependenceMain,
								std::fabs(mainBlack.at(x, y) - mainBright.at(x, y)));
							maxInteriorDependenceForeign = (std::max)(maxInteriorDependenceForeign,
								std::fabs(foreignBlack.at(x, y) - foreignBright.at(x, y)));
							maxInteriorRestoreMain = (std::max)(maxInteriorRestoreMain,
								std::fabs(mainBlack.at(x, y) - srcBlack.at(x, y)));
							maxInteriorRestoreForeign = (std::max)(maxInteriorRestoreForeign,
								std::fabs(foreignBlack.at(x, y) - srcBlack.at(x, y)));
						}
					}

				Assert::AreEqual(0.0, maxBarDiffMain, 0.0,
					Wide(std::string(c.name) + ": Apply leaves bar pixels bit-exact").c_str());
				Assert::AreEqual(0.0, maxBarDiffForeign, 0.0,
					Wide(std::string(c.name) + ": ApplyForeign leaves bar pixels bit-exact").c_str());
				Assert::AreEqual(0.0, maxInteriorDependenceMain, 0.05,
					Wide(std::string(c.name) + ": Apply active interior has zero bar-level bleed/halo").c_str());
				Assert::AreEqual(0.0, maxInteriorDependenceForeign, 0.05,
					Wide(std::string(c.name) + ": ApplyForeign active interior has zero bar-level bleed/halo").c_str());
				Assert::IsTrue(maxInteriorRestoreMain > 0.5,
					Wide(std::string(c.name) + ": Apply actively restores interior texture (>0.5 code)").c_str());
				Assert::IsTrue(maxInteriorRestoreForeign > 0.5,
					Wide(std::string(c.name) + ": ApplyForeign actively restores interior texture (>0.5 code)").c_str());

				// Same-input negative control (uncropped picture = full frame): without active-picture clamping,
				// black vs bright bar levels bleed across the boundary and contaminate interior edge pixels!
				Image uncroppedBlack, uncroppedForeignBlack, dummyA;
				Image uncroppedBright, uncroppedForeignBright, dummyB;
				runWithBarLevel(64.0, false, uncroppedBlack, uncroppedForeignBlack, dummyA);
				runWithBarLevel(512.0, false, uncroppedBright, uncroppedForeignBright, dummyB);
				double maxUncroppedEdgeBleed = 0.0;
				for (int y = c.y0; y < c.y1; ++y)
					for (int x = c.x0; x < c.x1; ++x)
						maxUncroppedEdgeBleed = (std::max)(maxUncroppedEdgeBleed,
							std::fabs(uncroppedBlack.at(x, y) - uncroppedBright.at(x, y)));
				Assert::IsTrue(maxUncroppedEdgeBleed > 1.0,
					Wide(std::string(c.name) + ": negative control (uncropped) exhibits bar-edge contamination (>1.0 code)").c_str());
			}

			// HIGH-NEW-01 border-grain N > 0 preservation & uncropped LaneSlot N -> 0 collapse negative control:
			// At H = 768, BlockSizeFor(768) == 16 (matching 1080p production block size; 5x5 NMIN halo = 32 px).
			// On a soft low-frequency background (F < FOCUS_LO -> texture boost w == 0) + attenuated film grain
			// bounded by flat black letterbox bars (y < 48, y >= 720):
			//  - Cropped path (params.picture set) skips uncropped LaneSlot P10 (0 lane reads, 2 visible fallbacks; E3a: this memo has
			//    no producer of the P10 crop variant, so the on-plane split remains the visible fallback),
			//    preserves border N > 0 within 32 px of the bar edge (y in [58, 64)), and restores border grain;
			//  - Same-input uncropped negative control acquires uncropped LaneSlot P10 (2 lane reads), whose flat-bar
			//    5x5 NMIN halo collapses border N -> 0 and kills border grain restoration while far interior still restores.
			{
				const int BW = 96, BH = 768, barY = 48;
				Assert::AreEqual(16, RegionEvidence::BlockSizeFor(BH), L"HIGH-NEW-01 precondition: 16 px lane block size");
				Image bg(BW, BH);
				for (int y = 0; y < BH; ++y)
					for (int x = 0; x < BW; ++x)
						bg.at(x, y) = 512.0 + 120.0 * std::sin(2.0 * 3.14159265358979323846 * static_cast<double>(x) / 32.0);
				std::mt19937 gRng(9104u);
				Image g0 = Quantised(Sum(bg, Grain(BW, BH, 2.5 * kCode8, false, gRng)));
				Image g1 = Quantised(Sum(bg, Grain(BW, BH, 1.2 * kCode8, false, gRng)));
				for (int y = 0; y < BH; ++y)
					if (y < barY || y >= BH - barY)
						for (int x = 0; x < BW; ++x)
						{
							g0.at(x, y) = 64.0;
							g1.at(x, y) = 64.0;
						}
				TexGuard gt0(gpu, UploadLuma(gpu, g0));
				TexGuard gt1(gpu, UploadLuma(gpu, g1));
				Assert::IsTrue(gt0.tex && gt1.tex);
				const pl_frame gpf0 = LumaFrame(gt0.tex), gpf1 = LumaFrame(gt1.tex);
				const double gCu = VpvGpu::CodeUnit(gt0.tex, gpf0.repr.bits, 10);
				const VpSkeleton::VariantKey gLaneKey = GrainSplit::Gpu::VariantFor(BW, BH, 1.0, 10);

				struct SplitGuard {
					pl_gpu g; GrainSplit::Gpu::Splitter s;
					explicit SplitGuard(pl_gpu gpuIn) : g(gpuIn) {}
					~SplitGuard() { s.Release(g); }
					SplitGuard(const SplitGuard&) = delete;
					SplitGuard& operator=(const SplitGuard&) = delete;
				};
				SplitGuard ls0(gpu), ls1(gpu);
				GrainSplit::Gpu::Options lo0, lo1;
				lo0.seq = 2501u; lo0.storage = GrainSplit::Storage::Compact;
				lo1.seq = 2502u; lo1.storage = GrainSplit::Storage::Compact;
				Assert::IsTrue(ls0.s.Compute(gpu, dev.dispatch, gt0.tex, 0, gCu, 1.0, 16, GrainSplit::DefaultParams(), lo0));
				Assert::IsTrue(ls1.s.Compute(gpu, dev.dispatch, gt1.tex, 0, gCu, 1.0, 16, GrainSplit::DefaultParams(), lo1));
				auto lf0 = std::make_shared<GrainSplit::Gpu::Frame>(ls0.s.Out());
				auto lf1 = std::make_shared<GrainSplit::Gpu::Frame>(ls1.s.Out());

				const pl_rect2df lbRect{ 0.0f, static_cast<float>(barY) / static_cast<float>(BH), 1.0f, static_cast<float>(BH - barY) / static_cast<float>(BH) };
				auto runBorderCase = [&](bool withCrop, int& outLaneReads, unsigned long long& outHits, unsigned long long& outFallbacks) -> Image {
					Vpv::Skeleton::OwnerGpuDevice ownerDev(gpu);
					VpSkeleton::SkeletonMemo memo;
					int laneTok = 0, fakeTag = 0x7022;
					outLaneReads = 0;
					struct Guard {
						VpSkeleton::SkeletonMemo& m; Vpv::Skeleton::OwnerGpuDevice& d; const void* tok;
						~Guard() { m.UnbindLane(tok); m.ReleaseGpuSpots(); d.Release(); }
					} mg{ memo, ownerDev, &laneTok };
					memo.SetHost(&memo);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 28);
					memo.SetGpuDevice(&ownerDev);
					VpSkeleton::LaneSlotSource lsrc;
					lsrc.token = &laneTok;
					lsrc.read = [lf0, lf1, &outLaneReads, &fakeTag, BW, BH](
						VpSkeleton::ProductId id, uint64_t seq, VpSkeleton::AcquireForm form, VpSkeleton::LaneSlotSource::Read* out) -> VpSkeleton::LaneSlotSource::State {
						if (id != VpSkeleton::kP10GrainSplit || form != VpSkeleton::AcquireForm::Gpu)
							return VpSkeleton::LaneSlotSource::State::NotLaneProduct;
						std::shared_ptr<GrainSplit::Gpu::Frame> chosen = (seq == 2501u) ? lf0 : (seq == 2502u ? lf1 : nullptr);
						if (!chosen) return VpSkeleton::LaneSlotSource::State::Absent;
						++outLaneReads;
						out->gpu.resource = static_cast<void*>(chosen.get());
						out->gpu.textureSet = &fakeTag;
						out->gpu.keepAlive = chosen;
						out->gpu.width = static_cast<uint32_t>(BW);
						out->gpu.height = static_cast<uint32_t>(BH);
						out->gpu.seq = seq;
						return VpSkeleton::LaneSlotSource::State::Present;
					};
					lsrc.matchesVariant = [gLaneKey](VpSkeleton::ProductId id, VpSkeleton::VariantKey v) -> bool {
						return id == VpSkeleton::kP10GrainSplit && v == gLaneKey;
					};
					memo.BindLane(std::move(lsrc), {});
					ModGuard mod(gpu);
					TextureRestore::Params p0 = Frame(2501u, 2.0), p1 = Frame(2502u, 2.0);
					p0.sceneReader = p1.sceneReader = &NoCutReader;
					p0.memo = p1.memo = &memo;
					if (withCrop) { p0.picture = lbRect; p1.picture = lbRect; }
					pl_frame o0{}, o1{};
					Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, gpf0, p0, o0), Wide(mod.mod.LastError()).c_str());
					Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, gpf1, p1, o1), Wide(mod.mod.LastError()).c_str());
					outHits = mod.mod.P11EnergyHits();
					outFallbacks = mod.mod.P11EnergyFallbacks();
					return Download(gpu, o1.planes[0].texture);
				};

				int cropReads = 0, uncropReads = 0;
				unsigned long long cropHits = 0, cropFbs = 0, uncropHits = 0, uncropFbs = 0;
				const Image cropOut = runBorderCase(true, cropReads, cropHits, cropFbs);
				const Image uncropOut = runBorderCase(false, uncropReads, uncropHits, uncropFbs);
				Assert::AreEqual(0, cropReads, L"HIGH-NEW-01: cropped letterbox must reject uncropped LaneSlot P10");
				Assert::AreEqual(0ull, cropHits);
				Assert::AreEqual(2ull, cropFbs);
				Assert::AreEqual(2, uncropReads, L"HIGH-NEW-01 negative control: uncropped frame must read LaneSlot P10");
				Assert::AreEqual(2ull, uncropHits);

				auto deltaRms = [&](const Image& out, int yStart, int yEnd) -> double {
					double s2 = 0.0; int cnt = 0;
					for (int y = yStart; y < yEnd; ++y)
						for (int x = 16; x < BW - 16; ++x)
						{
							const double d = out.at(x, y) - g1.at(x, y);
							s2 += d * d; ++cnt;
						}
					return std::sqrt(s2 / static_cast<double>((std::max)(1, cnt)));
				};
				// Border strip [barY + lowHaloPx, barY + 16) = [58, 64) sits 10..15 px inside active picture:
				// outside Low2's 10-px bar-cliff ringing halo (2 * HalfRadius(kSigmaBase)) and inside border tile
				// row 3 ([48, 64), center y = 56). On the uncropped LaneSlot P10 control, tile row 3 has collapsed
				// N = 0 (gain = 1.0 at y = 56) while tile row 4 (center y = 72) restores via its 3x3 binomial
				// blur touching row 5, so bilinear gain interpolation ramps linearly as w(y) = (y + 0.5 - 56) / 16
				// across the strip (w clamped at 0 below the row-3 centre, where both bilinear taps are collapsed).
				// Owner P-TD E4 bounds grain gain to <= 1 + kGrainGainBound (+10%), so restored fine-grain delta RMS
				// on sigma10 = 1.2 * kCode8 = 4.8 codes is <= kGrainGainBound * sigma10 = 0.48 codes.
				const double e4GrainDelta = TextureRestore::kGrainGainBound * (1.2 * kCode8);
				const double e4RestoreBar = 0.625 * e4GrainDelta;      // 0.30 codes
				const double e4OriginalCollapsedBar = 0.20 * e4GrainDelta;   // 0.096 codes: the original additive separation's collapsed level
				const int lowHaloPx = 2 * TextureRestore::HalfRadius(VpUnit::BandFromBase::kSigmaBase);
				const int stripStart = barY + lowHaloPx;
				const int stripEnd = barY + RegionEvidence::BlockSizeFor(BH);
				const double rowCentre = static_cast<double>(barY) + 0.5 * static_cast<double>(RegionEvidence::BlockSizeFor(BH));
				double rampSum2 = 0.0;
				for (int y = stripStart; y < stripEnd; ++y)
				{
					const double w = (std::max)(0.0, (static_cast<double>(y) + 0.5 - rowCentre) / static_cast<double>(RegionEvidence::BlockSizeFor(BH)));
					rampSum2 += w * w;
				}
				const double bilinearRampRms = std::sqrt(rampSum2 / static_cast<double>(stripEnd - stripStart));
				const double cropBorderRms = deltaRms(cropOut, stripStart, stripEnd);
				const double uncropBorderRms = deltaRms(uncropOut, stripStart, stripEnd);
				const double uncropFarInteriorRms = deltaRms(uncropOut, 200, 300);
				// Ceiling = the exact ramp RMS of the interior restoration + a 3-sigma finite-sample term: the standard error of an
				// RMS estimated from Npx samples is rms / sqrt(2 * Npx) (deltaRms reads x in [16, BW - 16) over the strip's rows).
				const double rampRms = bilinearRampRms * uncropFarInteriorRms;
				const double stripPx = static_cast<double>((stripEnd - stripStart) * (BW - 32));
				const double e4CollapsedBar = rampRms + 3.0 * rampRms / std::sqrt(2.0 * stripPx);
				Assert::IsTrue(cropBorderRms > e4RestoreBar,
					(L"HIGH-NEW-01: cropped active-picture grain must restore within 32 px of bar edge (N > 0), rms=" +
						std::to_wstring(cropBorderRms)).c_str());
				Assert::IsTrue(uncropBorderRms < e4CollapsedBar && uncropFarInteriorRms > e4RestoreBar,
					(L"HIGH-NEW-01 negative control: uncropped LaneSlot P10 collapses border tile N->0 (<= bilinear ramp ceiling + 3 se) while far interior restores (>0.30), border=" +
						std::to_wstring(uncropBorderRms) + L" ceiling=" + std::to_wstring(e4CollapsedBar) +
						L" interior=" + std::to_wstring(uncropFarInteriorRms)).c_str());
				Assert::IsTrue(cropBorderRms > uncropBorderRms + (e4RestoreBar - e4OriginalCollapsedBar),
					(L"HIGH-NEW-01: cropped border grain restoration must strictly beat collapsed uncropped LaneSlot control by the original 0.204-code separation, crop=" +
						std::to_wstring(cropBorderRms) + L" uncrop=" + std::to_wstring(uncropBorderRms)).c_str());
			}
		}

		// Audit CRITICAL #2 + HIGH-2 (B7 M-2 / RP-04): purely rebased (upstreamProcessed=false, upstreamModified=true,
		// fieldScale=0.5) letterbox-cropped frame:
		//  (a) with memo==nullptr, runs visible on-plane GrainSplit fallback honoring PictureBounds and ArenaRequests
		//      (honestly counted in P11EnergyFallbacks, never silently claimed as a hit), restores active interior,
		//      and keeps bars bit-exact with zero bar-level bleed;
		//  (b) with shared post-rebase P10 on memo, acquires shared P10 FIRST (2 hits, 0 fallbacks);
		//  (c) negative control with upstreamProcessed=true + rescaled (deband/pulse + rebase), declines P10/P11
		//      visibly and holds exact neutral unit gain (never re-estimating grain from a processed plane).
		//  P6-TR-TESTS (S03 N9): (c) now declines for the missing fitting product, not for "deband ran" (OD-23 = prepair-spec
		//  E1), (c2) pins that after deband the shared source product IS used, and (b2) pins the E3a aliasing guard (OD-24).
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreUpstreamModifiedRebasedCroppedRestoresActiveOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreUpstreamModifiedRebasedCroppedRestoresActiveOnly)
		{
			struct TexGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexGuard(const TexGuard&) = delete;
				TexGuard& operator=(const TexGuard&) = delete;
			};
			struct ModGuard
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ModGuard(pl_gpu g) : gpu(g) {}
				~ModGuard() { mod.Release(gpu); }
				ModGuard(const ModGuard&) = delete;
				ModGuard& operator=(const ModGuard&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			const int W = 256, H = 192;
			const int y0 = 24, y1 = H - 24;
			std::mt19937 rng(4409u);
			const Image scene = Scene(W, H, rng, 18.0);
			const Image sharpFull = Quantised(Dctq(Sum(scene, Grain(W, H, 1.5 * kCode8, false, rng)), 4.0));
			const Image coarseFull = Quantised(Dctq(Sum(scene, Grain(W, H, 1.5 * kCode8, false, rng)), 26.0));
			const pl_rect2df picRect{ 0.0f, static_cast<float>(y0) / static_cast<float>(H), 1.0f, static_cast<float>(y1) / static_cast<float>(H) };

			auto stamp = [&](const Image& src, double barLevel) -> Image {
				Image o = src;
				for (int y = 0; y < H; ++y)
					if (y < y0 || y >= y1)
						for (int x = 0; x < W; ++x) o.at(x, y) = barLevel;
				return o;
			};

			auto runUpstreamMod = [&](double barLevel, bool useCrop, Image& outImg, Image& srcImg,
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena = nullptr) {
				const Image f0 = stamp(sharpFull, barLevel);
				const Image f1 = stamp(coarseFull, barLevel);
				srcImg = f1;
				TexGuard t0(gpu, UploadLuma(gpu, f0));
				TexGuard t1(gpu, UploadLuma(gpu, f1));
				Assert::IsTrue(t0.tex && t1.tex);

				ModGuard mod(gpu);
				TextureRestore::Params p0 = Frame(3101u, 2.0);
				TextureRestore::Params p1 = Frame(3102u, 2.0);
				p0.sceneReader = p1.sceneReader = &NoCutReader;
				p0.fieldScale = p0.fieldScaleX = 0.5;
				p1.fieldScale = p1.fieldScaleX = 0.5;
				p0.arena = p1.arena = arena;
				if (useCrop) { p0.picture = picRect; p1.picture = picRect; }

				pl_frame o0{}, o1{};
				if (arena) arena->BeginFrame();
				Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, LumaFrame(t0.tex), p0, o0, true), Wide(mod.mod.LastError()).c_str());
				if (arena) arena->BeginFrame();
				Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, LumaFrame(t1.tex), p1, o1, true), Wide(mod.mod.LastError()).c_str());
				Assert::IsTrue(o1.planes[0].texture != t1.tex,
					L"rebased cropped plane without shared P10 must actively restore via visible on-plane fallback");
				Assert::AreEqual(0ull, mod.mod.P11EnergyHits(),
					L"rebased on-plane GrainSplit fallback with memo==nullptr must not silently claim P11/P10 hits");
				Assert::AreEqual(2ull, mod.mod.P11EnergyFallbacks(),
					L"rebased on-plane GrainSplit fallback with memo==nullptr must record 2 visible fallbacks");
				Assert::IsTrue(mod.mod.LastP11EnergyFallback().find("on-plane GrainSplit fallback") != std::string::npos,
					L"rebased on-plane GrainSplit fallback must record non-empty fallback reason");
				if (arena) Assert::IsFalse(mod.mod.ScratchShort(), L"arena-backed rebased fallback has zero scratch shortage");
				outImg = Download(gpu, o1.planes[0].texture);
			};

			// CPU IngestBandStats active-rect masking regression (MEDIUM #9): changing bar level (64 vs 512)
			// must produce exact 0.0 difference on active-picture tile energy and grain stats (no bar edge-clamping poison).
			{
				TextureRestore::Params pc = Frame(3101u, 2.0);
				pc.picture = picRect;
				const int tw = (W + 15) / 16, th = (H + 15) / 16;
				const TextureRestoreModel::IngestedTileStats sDark = TextureRestoreModel::IngestBandStats(stamp(sharpFull, 64.0), 1.0, 16, pc, tw, th, 16, 1.0);
				const TextureRestoreModel::IngestedTileStats sBright = TextureRestoreModel::IngestBandStats(stamp(sharpFull, 512.0), 1.0, 16, pc, tw, th, 16, 1.0);
				double maxStatDiff = 0.0;
				double minBorderGrain = 1e9;
				for (int ty = 0; ty < th; ++ty)
					for (int tx = 0; tx < tw; ++tx)
					{
						const auto& gd = sDark.grain.at(tx, ty);
						const auto& gb = sBright.grain.at(tx, ty);
						const auto& ed = sDark.energy.at(tx, ty);
						const auto& eb = sBright.energy.at(tx, ty);
						maxStatDiff = (std::max)(maxStatDiff, std::fabs(gd.x - gb.x));
						maxStatDiff = (std::max)(maxStatDiff, std::fabs(gd.y - gb.y));
						maxStatDiff = (std::max)(maxStatDiff, std::fabs(ed.x - eb.x));
						maxStatDiff = (std::max)(maxStatDiff, std::fabs(ed.y - eb.y));
						maxStatDiff = (std::max)(maxStatDiff, std::fabs(ed.z - eb.z));
						if (gd.x >= 0.0) minBorderGrain = (std::min)(minBorderGrain, gd.x);
					}
				Assert::AreEqual(0.0, maxStatDiff, 0.0, L"IngestBandStats active-rect masking is bit-invariant to letterbox bar level");
				Assert::IsTrue(minBorderGrain > 0.1, L"IngestBandStats does not collapse sp.N to zero near letterbox crop borders");
			}

			Image outDark, srcDark, outBright, srcBright;
			runUpstreamMod(64.0, true, outDark, srcDark);
			runUpstreamMod(512.0, true, outBright, srcBright);

			// Arena accounting check (HIGH-2): TextureRestore::ArenaRequests covers localSplit working textures cleanly.
			{
				VpSkeleton::PlTexBackend backend(gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				ScopedArenaRelease arenaGuard(arena);
				const auto reqs = TextureRestore::ArenaRequests(gpu, W, H);
				Assert::IsFalse(reqs.empty(), L"TextureRestore::ArenaRequests returns mapped arena shapes");
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(reqs, VpSkeleton::Tier::T2)), L"arena reserve");
				Image outArena, srcArena;
				runUpstreamMod(64.0, true, outArena, srcArena, &arena);
				Assert::AreEqual(uint64_t(0), arena.Exhausted(), L"arena-backed localSplit fallback never exhausts");
				Assert::AreEqual(uint64_t(0), arena.Shed(), L"arena-backed localSplit fallback is not shed at T2");
				Assert::IsTrue(arena.Acquired() > 0, L"arena-backed localSplit fallback actually acquires scratch textures");
				Assert::IsFalse(arena.FrameDecision().engaged, L"scratch_arena remains released");
				Assert::AreEqual(0.0, MaxAbsDiff(outArena, outDark), 0.0, L"arena-backed rebased fallback matches private output bit-for-bit");
			}

			double maxBarDiff = 0.0, maxInteriorBleed = 0.0, maxInteriorRestore = 0.0;
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					if (y < y0 || y >= y1)
					{
						maxBarDiff = (std::max)(maxBarDiff, std::fabs(outDark.at(x, y) - srcDark.at(x, y)));
						maxBarDiff = (std::max)(maxBarDiff, std::fabs(outBright.at(x, y) - srcBright.at(x, y)));
					}
					else
					{
						maxInteriorBleed = (std::max)(maxInteriorBleed, std::fabs(outDark.at(x, y) - outBright.at(x, y)));
						maxInteriorRestore = (std::max)(maxInteriorRestore, std::fabs(outDark.at(x, y) - srcDark.at(x, y)));
					}
				}
			Assert::AreEqual(0.0, maxBarDiff, 0.0, L"rebased letterbox bars remain bit-exact");
			Assert::AreEqual(0.0, maxInteriorBleed, 0.05, L"rebased active interior has zero bar bleed");
			Assert::IsTrue(maxInteriorRestore > 0.5, L"rebased active interior restores > 0.5 code");

			// (b) Shared post-rebase P10 on memo (uncropped purely rebased) + cropped rebased refusal of shared P10
			//     + (c) upstreamProcessed=true negative control (deband/pulse + rebase).
			{
				const Image f0 = stamp(sharpFull, 64.0);
				const Image f1 = stamp(coarseFull, 64.0);
				TexGuard t0(gpu, UploadLuma(gpu, f0));
				TexGuard t1(gpu, UploadLuma(gpu, f1));
				TexGuard tFull0(gpu, UploadLuma(gpu, sharpFull));
				TexGuard tFull1(gpu, UploadLuma(gpu, coarseFull));
				Assert::IsTrue(t0.tex && t1.tex && tFull0.tex && tFull1.tex);

				P11MemoRig rig(gpu);
				const pl_frame pf0 = LumaFrame(t0.tex), pf1 = LumaFrame(t1.tex);
				const pl_frame pfFull0 = LumaFrame(tFull0.tex), pfFull1 = LumaFrame(tFull1.tex);
				const double cu = VpvGpu::CodeUnit(tFull0.tex, pfFull0.repr.bits, 10);
				const double trScale = TextureRestore::Scale(H);
				rig.OfferP10(dev.dispatch, 3201u, tFull0.tex, cu, trScale, 0, 0, W, H);
				rig.OfferP10(dev.dispatch, 3202u, tFull1.tex, cu, trScale, 0, 0, W, H);

				// (b1) Uncropped purely rebased (upstreamProcessed=false, upstreamModified=true, fieldScale=0.5) queries shared P10 FIRST.
				ModGuard modShared(gpu);
				TextureRestore::Params ps0 = Frame(3201u, 2.0);
				TextureRestore::Params ps1 = Frame(3202u, 2.0);
				ps0.sceneReader = ps1.sceneReader = &NoCutReader;
				ps0.fieldScale = ps0.fieldScaleX = 0.5;
				ps1.fieldScale = ps1.fieldScaleX = 0.5;
				ps0.memo = ps1.memo = &rig.memo;
				pl_frame os0{}, os1{};
				Assert::IsTrue(modShared.mod.Apply(gpu, dev.dispatch, pfFull0, ps0, os0, true), Wide(modShared.mod.LastError()).c_str());
				Assert::IsTrue(modShared.mod.Apply(gpu, dev.dispatch, pfFull1, ps1, os1, true), Wide(modShared.mod.LastError()).c_str());
				Assert::IsTrue(os1.planes[0].texture != tFull1.tex, L"shared post-rebase P10 actively restores uncropped rebased plane");
				Assert::AreEqual(2ull, modShared.mod.P11EnergyHits(), L"shared post-rebase P10 counts 2 energy hits");
				Assert::AreEqual(0ull, modShared.mod.P11EnergyFallbacks(), L"shared post-rebase P10 records 0 fallbacks");
				Assert::IsTrue(modShared.mod.LastP11EnergyFallback().empty(), L"shared post-rebase P10 clears fallback reason");

				// (b2) HIGH-NEW-01: cropped rebased plane skips uncropped shared P10 on memo and runs visible on-plane fallback.
				ModGuard modCroppedMemo(gpu);
				TextureRestore::Params pc0 = ps0, pc1 = ps1;
				pc0.picture = pc1.picture = picRect;
				pl_frame oc0{}, oc1{};
				Assert::IsTrue(modCroppedMemo.mod.Apply(gpu, dev.dispatch, pf0, pc0, oc0, true), Wide(modCroppedMemo.mod.LastError()).c_str());
				Assert::IsTrue(modCroppedMemo.mod.Apply(gpu, dev.dispatch, pf1, pc1, oc1, true), Wide(modCroppedMemo.mod.LastError()).c_str());
				Assert::IsTrue(oc1.planes[0].texture != t1.tex, L"cropped rebased plane restores via on-plane GrainSplit fallback");
				Assert::AreEqual(0ull, modCroppedMemo.mod.P11EnergyHits(), L"HIGH-NEW-01: cropped rebased plane must skip uncropped shared P10");
				Assert::AreEqual(2ull, modCroppedMemo.mod.P11EnergyFallbacks(), L"HIGH-NEW-01: cropped rebased plane records 2 visible fallbacks");
				Assert::IsTrue(modCroppedMemo.mod.LastP11EnergyFallback().find("active-picture crop") != std::string::npos);
				// P6-TR-TESTS (OD-24 = prepair-spec.md E3a): the plane now asks for the P10 CROP variant. This rig's producer answers
				// with its uncropped frame (stamped full plane), which CheckFit rejects against the crop rect (WrongSize), so the
				// aliasing guard keeps it out and the visible on-plane split runs on both frames.
				Assert::AreEqual(2ull, modCroppedMemo.mod.LocalSplitRuns(),
					L"E3a: an uncropped P10 never serves a crop key; the on-plane split runs once per frame");

				// (c) upstreamProcessed=true (deband ran) + rescaled + CROPPED, the memo offering only an UNCROPPED P10.
				//     P6-TR-TESTS (OD-23 = prepair-spec.md E1): the superseded pin was "deband/pulse -> decline (early exit)". Under
				//     E1 the decline here is for the missing product (the uncropped P10 does not fit the crop rect, P11 does not
				//     span the rebased plane), and a processed plane never takes the on-plane split: neutral, visible, no re-estimate.
				ModGuard modProc(gpu);
				TextureRestore::Params pp0 = pc0, pp1 = pc1;
				pp0.upstreamProcessed = pp1.upstreamProcessed = true;
				pl_frame op0{}, op1{};
				Assert::IsTrue(modProc.mod.Apply(gpu, dev.dispatch, pf0, pp0, op0, true), Wide(modProc.mod.LastError()).c_str());
				Assert::IsTrue(modProc.mod.Apply(gpu, dev.dispatch, pf1, pp1, op1, true), Wide(modProc.mod.LastError()).c_str());
				Assert::IsTrue(op0.planes[0].texture == t0.tex && op1.planes[0].texture == t1.tex,
					L"upstreamProcessed=true + rescaled + cropped without a fitting product holds exact neutral pass-through (0 GPU passes)");
				Assert::AreEqual(0ull, modProc.mod.P11EnergyHits(), L"upstreamProcessed=true + rescaled must record 0 P11/P10 hits");
				Assert::AreEqual(2ull, modProc.mod.P11EnergyFallbacks(), L"upstreamProcessed=true + rescaled must record 2 visible fallbacks");
				Assert::IsFalse(modProc.mod.LastP11EnergyFallback().empty(), L"E1: the decline has a visible reason");
				Assert::AreEqual(0ull, modProc.mod.LocalSplitRuns(), L"E1: no on-plane split on a processed plane (no grain re-estimate)");
				Assert::IsFalse(modProc.mod.LastYieldedToPulse(), L"E1: deband is not a pulse yield");
				Assert::AreEqual(0.0, MaxAbsDiff(Download(gpu, op1.planes[0].texture), f1), 0.0,
					L"upstreamProcessed=true + rescaled output is bit-identical to input");

				// (c2) P6-TR-TESTS (OD-23 = prepair-spec.md E1): upstreamProcessed=true (deband ran) + rescaled, UNCROPPED, with the
				//      shared post-rebase P10 that (b1) used. Texture restore acts on the source product: 2 hits, 0 fallbacks, no
				//      on-plane split, and (same pixels, history and product; upstreamProcessed gates acquisition only) the output is
				//      (b1)'s bit for bit. Negative control (production, c9a7edae8 early exit): output == input, which (b1) asserts
				//      is not its output ("actively restores"). RED at c9a7edae8; GREEN when P-REPAIR blue E1 lands.
				const Image imgShared = Download(gpu, os1.planes[0].texture);
				ModGuard modProcShared(gpu);
				TextureRestore::Params pd0 = ps0, pd1 = ps1;
				pd0.upstreamProcessed = pd1.upstreamProcessed = true;
				pl_frame od0{}, od1{};
				Assert::IsTrue(modProcShared.mod.Apply(gpu, dev.dispatch, pfFull0, pd0, od0, true), Wide(modProcShared.mod.LastError()).c_str());
				Assert::IsTrue(modProcShared.mod.Apply(gpu, dev.dispatch, pfFull1, pd1, od1, true), Wide(modProcShared.mod.LastError()).c_str());
				Assert::AreEqual(2ull, modProcShared.mod.P11EnergyHits(), L"E1: after deband the shared post-rebase P10 is acquired");
				Assert::AreEqual(0ull, modProcShared.mod.P11EnergyFallbacks(), L"E1: after deband with a shared P10 no fallback");
				Assert::AreEqual(0ull, modProcShared.mod.LocalSplitRuns(), L"E1: the shared product, not an on-plane split");
				Assert::IsTrue(Download(gpu, od1.planes[0].texture).v == imgShared.v,
					L"E1: after deband texture restore equals the unprocessed run on the same shared P10, bit for bit");
				Assert::IsTrue(MaxAbsDiff(imgShared, coarseFull) > 0.5,
					L"control: the unprocessed run restores (> 0.5 code), so output == input would fail the equality");
			}

			// Same-input negative control (uncropped): omitting PictureBounds bleeds bar level across boundary.
			Image uncroppedDark, dummyA, uncroppedBright, dummyB;
			runUpstreamMod(64.0, false, uncroppedDark, dummyA);
			runUpstreamMod(512.0, false, uncroppedBright, dummyB);
			double maxUncroppedBleed = 0.0;
			for (int y = y0; y < y1; ++y)
				for (int x = 0; x < W; ++x)
					maxUncroppedBleed = (std::max)(maxUncroppedBleed, std::fabs(uncroppedDark.at(x, y) - uncroppedBright.at(x, y)));
			Assert::IsTrue(maxUncroppedBleed > 1.0, L"negative control: uncropped rebased frame bleeds bar edge (> 1.0 code)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreGpuFadePartialReducesReferencesAndMissingKeepRestartsVisibly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreGpuFadePartialReducesReferencesAndMissingKeepRestartsVisibly)
		{
			struct TexScopeGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexScopeGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexScopeGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexScopeGuard(const TexScopeGuard&) = delete;
				TexScopeGuard& operator=(const TexScopeGuard&) = delete;
			};
			struct ScopedTrModule
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ScopedTrModule(pl_gpu g) : gpu(g) {}
				~ScopedTrModule() { mod.Release(gpu); }
				ScopedTrModule(const ScopedTrModule&) = delete;
				ScopedTrModule& operator=(const ScopedTrModule&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			auto downloadChecked = [&](pl_tex tex) -> Image {
				Assert::IsNotNull(tex, L"download source texture must not be null");
				Assert::IsNotNull(tex->params.format, L"download source format must not be null");
				pl_tex_params rp{};
				rp.w = tex->params.w;
				rp.h = tex->params.h;
				rp.format = tex->params.format;
				rp.host_readable = true;
				rp.blit_dst = true;
				TexScopeGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex, L"host-readable staging texture creation");
				pl_tex_blit_params bp{};
				bp.src = tex;
				bp.dst = readable.tex;
				Assert::IsTrue(tex->params.blit_src && readable.tex->params.blit_dst, L"pl_tex_blit to staging texture requires blit_src/blit_dst");
				pl_tex_blit(gpu, &bp);
				const int nc = tex->params.format->num_components;
				std::vector<uint16_t> raw(static_cast<size_t>(rp.w) * rp.h * nc, 0u);
				pl_tex_transfer_params dp{};
				dp.tex = readable.tex;
				dp.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dp), L"pl_tex_download from staging texture");
				Image out(rp.w, rp.h);
				for (size_t i = 0; i < out.v.size(); ++i)
					out.v[i] = raw[i * static_cast<size_t>(nc)] / 64.0;
				return out;
			};

			// Build an in-focus textured patch confined to the interior (x in [48, 208), y in [16, 112)) with flat
			// quiet left/right margins at the same luma 512.0 (so P11's quiet-block NLF estimator measures true low
			// grain N and places the fine/mid carriers cleanly into T1/T2 rather than saturating kGrainGainBound).
			// The low-band pedestal stays constant at 512.0 (zero low-band diff << allow2, so noFade never restarts),
			// mid-band sine keeps F >> kFocusHi and T2 ratio ~0.88 > kMidLossHi, and fine Nyquist carrier (22 -> 11.5)
			// keeps both fade_keep2 = 0.65^2 = 0.4225 (gT1 ~ 1.22) and fade_keep2 = 1.0 (gT1 ~ 1.88) strictly inside (1.0, cap = 2.0).
			constexpr double kPi = 3.14159265358979323846;
			std::mt19937 rng(9101u);
			const Image grain0 = Grain(kW, kH, 0.5 * kCode8, false, rng);
			const Image grain1 = Grain(kW, kH, 0.5 * kCode8, false, rng);
			Image raw0(kW, kH), raw1(kW, kH);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const bool inPatch = (x >= 48 && x < kW - 48 && y >= 16 && y < kH - 16);
					const double mid = inPatch ? (26.0 * std::sin(2.0 * kPi * x / 9.0) * std::cos(2.0 * kPi * y / 9.0)) : 0.0;
					const double checker = inPatch ? (((x + y) & 1) == 0 ? 1.0 : -1.0) : 0.0;
					raw0.at(x, y) = 512.0 + mid + 22.0 * checker + grain0.at(x, y);
					raw1.at(x, y) = 512.0 + 0.94 * mid + 11.5 * checker + grain1.at(x, y);
				}
			}
			const Image in0 = Quantised(raw0);
			const Image in1 = Quantised(raw1);

			P11MemoRig rigPartial(gpu), rigNoFade(gpu), rigNoKeep(gpu), rigFresh(gpu);
			rigPartial.Offer(9101u, in0, true);
			rigPartial.Offer(9102u, in1, true);
			rigNoFade.Offer(9101u, in0, true);
			rigNoFade.Offer(9102u, in1, true);
			rigNoKeep.Offer(9101u, in0, true);
			rigNoKeep.Offer(9102u, in1, true);
			rigFresh.Offer(9102u, in1, true);

			TexScopeGuard tex0(gpu, UploadLuma(gpu, in0));
			TexScopeGuard tex1(gpu, UploadLuma(gpu, in1));
			Assert::IsTrue(tex0.tex != nullptr && tex1.tex != nullptr, L"fade test input textures created");

			ScopedTrModule modPartial(gpu), modNoFade(gpu), modNoKeep(gpu), modFresh(gpu);

			VpDetailRestore::SceneReaderFn fadePartialReader = [](uint64_t seq, FrameAnalysis::Scene& sc) -> bool {
				sc = FrameAnalysis::Scene();
				sc.confirmed = true;
				if (seq == 9102u)
				{
					sc.fade = true;
					sc.fadeKeep = 0.65f;
				}
				else
				{
					sc.fadeKeep = 1.0f;
				}
				return true;
			};
			VpDetailRestore::SceneReaderFn noFadeReader = [](uint64_t, FrameAnalysis::Scene& sc) -> bool {
				sc = FrameAnalysis::Scene();
				sc.confirmed = true;
				sc.fadeKeep = 1.0f;
				return true;
			};
			VpDetailRestore::SceneReaderFn fadeMissingKeepReader = [](uint64_t seq, FrameAnalysis::Scene& sc) -> bool {
				sc = FrameAnalysis::Scene();
				sc.confirmed = true;
				if (seq == 9102u)
				{
					sc.fade = true;
					sc.fadeKeep = -1.0f;   // missing U7 v3 keep -> visible full restart
				}
				else
				{
					sc.fadeKeep = 1.0f;
				}
				return true;
			};

			auto runPair = [&](TextureRestore::Module& m, VpSkeleton::SkeletonMemo& memo, VpDetailRestore::SceneReaderFn reader) -> Image {
				TextureRestore::Params p1 = Frame(9101u, 2.0);
				TextureRestore::Params p2 = Frame(9102u, 2.0);
				p1.memo = p2.memo = &memo;
				p1.sceneReader = p2.sceneReader = reader;
				pl_frame o1{}, o2{};
				Assert::IsTrue(m.Apply(gpu, dev.dispatch, LumaFrame(tex0.tex), p1, o1), Wide(m.LastError()).c_str());
				Assert::IsTrue(m.Apply(gpu, dev.dispatch, LumaFrame(tex1.tex), p2, o2), Wide(m.LastError()).c_str());
				Assert::AreEqual(0ull, m.Failures());
				return downloadChecked(o2.planes[0].texture);
			};

			const Image imgPartial = runPair(modPartial.mod, rigPartial.memo, fadePartialReader);
			const Image imgNoFade = runPair(modNoFade.mod, rigNoFade.memo, noFadeReader);
			const Image imgNoKeep = runPair(modNoKeep.mod, rigNoKeep.memo, fadeMissingKeepReader);

			TextureRestore::Params pFresh = Frame(9102u, 2.0);
			pFresh.memo = &rigFresh.memo;
			pFresh.sceneReader = noFadeReader;
			pl_frame outFresh{};
			Assert::IsTrue(modFresh.mod.Apply(gpu, dev.dispatch, LumaFrame(tex1.tex), pFresh, outFresh), Wide(modFresh.mod.LastError()).c_str());
			const Image imgFresh = downloadChecked(outFresh.planes[0].texture);

			auto restoredEnergy = [&](const Image& out) -> double {
				double sumSq = 0.0;
				int count = 0;
				for (int y = 16; y < kH - 16; ++y)
				{
					for (int x = 16; x < kW - 16; ++x)
					{
						const double d = out.at(x, y) - in1.at(x, y);
						sumSq += d * d;
						++count;
					}
				}
				return sumSq / (std::max)(1, count);
			};

			const double eFresh = restoredEnergy(imgFresh);
			const double ePartial = restoredEnergy(imgPartial);
			const double eNoFade = restoredEnergy(imgNoFade);

			Assert::AreEqual(1ull, modPartial.mod.ScenePartials(), L"fade with fadeKeep=0.65 increments ScenePartials");
			Assert::AreEqual(0ull, modPartial.mod.SceneFadeRestarts(), L"fade with valid keep does not fade-restart");
			Assert::IsFalse(modPartial.mod.SceneJudgeUnavailable(), L"fade with valid keep is not unavailable");
			Assert::AreEqual(0.65f, modPartial.mod.LastHistoryKeep(), 1e-6f, L"LastHistoryKeep latches 0.65f");

			Assert::AreEqual(0ull, modNoFade.mod.ScenePartials(), L"no-fade control records 0 ScenePartials");
			Assert::AreEqual(1.0f, modNoFade.mod.LastHistoryKeep(), 1e-6f, L"no-fade control keeps LastHistoryKeep == 1.0f");

			Assert::IsTrue(ePartial > eFresh + 0.15, L"fade partial reset retains reduced history above cold restart");
			Assert::IsTrue(eNoFade > ePartial + 0.50, L"fade_keep2 = 0.65^2 reduces restored energy strictly below unattenuated no-fade");

			Assert::AreEqual(1ull, modNoKeep.mod.SceneFadeRestarts(), L"fade without keep increments SceneFadeRestarts");
			Assert::AreEqual(0ull, modNoKeep.mod.ScenePartials(), L"fade without keep does not count as partial");
			Assert::IsTrue(modNoKeep.mod.SceneJudgeUnavailable(), L"fade without keep visibly marks SceneJudgeUnavailable");
			Assert::AreEqual(std::string(VpDetailRestore::SceneFadeWithoutKeepWhy()), std::string(modNoKeep.mod.SceneJudgeWhy()));
			Assert::AreEqual(0.0f, modNoKeep.mod.LastHistoryKeep(), 1e-6f, L"fade without keep zeroes LastHistoryKeep");
			Assert::IsTrue(imgNoKeep.v == imgFresh.v, L"fade without keep restarts bit-identically to a cold module");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreGpuLocalExtremaClampBoundsStepEdgeHalosUncroppedAndCropped)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreGpuLocalExtremaClampBoundsStepEdgeHalosUncroppedAndCropped)
		{
			struct TexScopeGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexScopeGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexScopeGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexScopeGuard(const TexScopeGuard&) = delete;
				TexScopeGuard& operator=(const TexScopeGuard&) = delete;
			};
			struct ScopedTrModule
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ScopedTrModule(pl_gpu g) : gpu(g) {}
				~ScopedTrModule() { mod.Release(gpu); }
				ScopedTrModule(const ScopedTrModule&) = delete;
				ScopedTrModule& operator=(const ScopedTrModule&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			auto downloadChecked = [&](pl_tex tex) -> Image {
				Assert::IsNotNull(tex, L"download source texture must not be null");
				pl_tex_params rp{};
				rp.w = tex->params.w;
				rp.h = tex->params.h;
				rp.format = tex->params.format;
				rp.host_readable = true;
				rp.blit_dst = true;
				TexScopeGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex, L"staging texture created");
				pl_tex_blit_params bp{};
				bp.src = tex;
				bp.dst = readable.tex;
				Assert::IsTrue(tex->params.blit_src && readable.tex->params.blit_dst, L"pl_tex_blit requires blit_src/blit_dst");
				pl_tex_blit(gpu, &bp);
				const int nc = tex->params.format->num_components;
				std::vector<uint16_t> raw(static_cast<size_t>(rp.w) * rp.h * nc, 0u);
				pl_tex_transfer_params dp{};
				dp.tex = readable.tex;
				dp.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dp), L"pl_tex_download succeeded");
				Image out(rp.w, rp.h);
				for (size_t i = 0; i < out.v.size(); ++i)
					out.v[i] = raw[i * static_cast<size_t>(nc)] / 64.0;
				return out;
			};

			// 128x128 frame with flat left/right margins (exact N = 0 -> slack = 0), 200 -> 700 step edge at x = 64,
			// pure step-edge rows y in [54, 74), and high-focus carrier rows y in [24, 54) U [74, 104) attenuated by 0.84
			// on Frame 2 so tiles spanning y in [48, 80) carry active gT1/gT2 > 1.1 with g.w == 0.
			const int W = 128, H = 128;
			const int barY0 = 16, barY1 = H - 16;
			auto makeStepFrame = [&](double carrierScale, bool withBars) -> Image {
				Image img(W, H, 200.0);
				for (int y = 0; y < H; ++y)
				{
					if (withBars && (y < barY0 || y >= barY1))
					{
						for (int x = 0; x < W; ++x)
							img.at(x, y) = 64.0;
						continue;
					}
					for (int x = 0; x < W; ++x)
					{
						double v = (x < W / 2) ? 200.0 : 700.0;
						const bool inCarrierRows = (y >= 24 && y < 54) || (y >= 74 && y < 104);
						if (inCarrierRows && x >= 32 && x < 96)
							v += (55.0 * carrierScale) * std::sin(0.9 * x) * std::cos(0.8 * y);
						img.at(x, y) = std::round(v);
					}
				}
				return img;
			};

			auto stepExcursion = [](const Image& img, int x0, int x1, int y0, int y1) -> double {
				double exc = 0.0;
				for (int y = y0; y < y1; ++y)
				{
					for (int x = x0; x < x1; ++x)
					{
						const double c = img.at(x, y);
						exc = (std::max)(exc, (std::max)(200.0 - c, c - 700.0));
					}
				}
				return exc;
			};

			// 1. Uncropped Module::Apply (compiles applyCache.applyHeader[2] vs applyHeader[0] negative control).
			{
				const Image f0 = makeStepFrame(1.0, false);
				const Image f1 = makeStepFrame(0.84, false);
				P11MemoRig rigOff(gpu), rigOn(gpu);
				rigOff.Offer(9201u, f0, true);
				rigOff.Offer(9202u, f1, true);
				rigOn.Offer(9201u, f0, true);
				rigOn.Offer(9202u, f1, true);
				TexScopeGuard t0(gpu, UploadLuma(gpu, f0));
				TexScopeGuard t1(gpu, UploadLuma(gpu, f1));
				Assert::IsTrue(t0.tex != nullptr && t1.tex != nullptr);

				ScopedTrModule modOff(gpu), modOn(gpu);
				auto runUncropped = [&](TextureRestore::Module& m, VpSkeleton::SkeletonMemo& memo, bool clampOn) -> Image {
					TextureRestore::Params p0 = Frame(9201u, 1.8);
					TextureRestore::Params p1 = Frame(9202u, 1.8);
					p0.sceneReader = p1.sceneReader = &NoCutReader;
					p0.memo = p1.memo = &memo;
					p0.localExtremaClamp = p1.localExtremaClamp = clampOn;
					pl_frame o0{}, o1{};
					Assert::IsTrue(m.Apply(gpu, dev.dispatch, LumaFrame(t0.tex), p0, o0), Wide(m.LastError()).c_str());
					Assert::IsTrue(m.Apply(gpu, dev.dispatch, LumaFrame(t1.tex), p1, o1), Wide(m.LastError()).c_str());
					Assert::AreEqual(0ull, m.Failures());
					return downloadChecked(o1.planes[0].texture);
				};

				const Image outOff = runUncropped(modOff.mod, rigOff.memo, false);
				const Image outOn = runUncropped(modOn.mod, rigOn.memo, true);
				const double excOff = stepExcursion(outOff, 48, 80, 59, 69);
				const double excOn = stepExcursion(outOn, 48, 80, 59, 69);
				Assert::IsTrue(excOff > 1.0, L"negative control: uncropped localExtremaClamp=false overshoots 200->700 step edge");
				Assert::IsTrue(excOn <= 0.1 && excOn < excOff, L"uncropped localExtremaClamp=true bounds step-edge halo within [200, 700]");
			}

			// 2. Cropped Module::Apply (applyCache.applyHeader[3]) AND cropped Module::ApplyForeign (foreignCache.applyHeader[3]).
			{
				const Image cf0 = makeStepFrame(1.0, true);
				const Image cf1 = makeStepFrame(0.84, true);
				TexScopeGuard ct0(gpu, UploadLuma(gpu, cf0));
				TexScopeGuard ct1(gpu, UploadLuma(gpu, cf1));
				Assert::IsTrue(ct0.tex != nullptr && ct1.tex != nullptr);

				const pl_frame pf0 = LumaFrame(ct0.tex);
				const double cu = VpvGpu::CodeUnit(ct0.tex, pf0.repr.bits, 10);
				P11MemoRig rigCropOff(gpu), rigCropOn(gpu);
				rigCropOff.OfferP10(dev.dispatch, 9211u, ct0.tex, cu, 1.0, 0, barY0, W, barY1);
				rigCropOff.OfferP10(dev.dispatch, 9212u, ct1.tex, cu, 1.0, 0, barY0, W, barY1);
				rigCropOn.OfferP10(dev.dispatch, 9211u, ct0.tex, cu, 1.0, 0, barY0, W, barY1);
				rigCropOn.OfferP10(dev.dispatch, 9212u, ct1.tex, cu, 1.0, 0, barY0, W, barY1);

				const pl_rect2df cropRect{ 0.0f, static_cast<float>(barY0) / static_cast<float>(H),
					1.0f, static_cast<float>(barY1) / static_cast<float>(H) };

				ScopedTrModule modCropOff(gpu), modCropOn(gpu);
				auto runCropped = [&](TextureRestore::Module& m, VpSkeleton::SkeletonMemo& memo, bool clampOn) -> Image {
					TextureRestore::Params p0 = Frame(9211u, 1.8);
					TextureRestore::Params p1 = Frame(9212u, 1.8);
					p0.sceneReader = p1.sceneReader = &NoCutReader;
					p0.memo = p1.memo = &memo;
					p0.picture = p1.picture = cropRect;
					p0.localExtremaClamp = p1.localExtremaClamp = clampOn;
					pl_frame o0{}, o1{};
					Assert::IsTrue(m.Apply(gpu, dev.dispatch, LumaFrame(ct0.tex), p0, o0), Wide(m.LastError()).c_str());
					Assert::IsTrue(m.Apply(gpu, dev.dispatch, LumaFrame(ct1.tex), p1, o1), Wide(m.LastError()).c_str());
					Assert::AreEqual(0ull, m.Failures());
					return downloadChecked(o1.planes[0].texture);
				};

				const Image cropOutOff = runCropped(modCropOff.mod, rigCropOff.memo, false);
				const Image cropOutOn = runCropped(modCropOn.mod, rigCropOn.memo, true);

				double maxBarDiff = 0.0;
				for (int y = 0; y < H; ++y)
				{
					if (y < barY0 || y >= barY1)
					{
						for (int x = 0; x < W; ++x)
						{
							maxBarDiff = (std::max)(maxBarDiff, std::fabs(cropOutOn.at(x, y) - 64.0));
							maxBarDiff = (std::max)(maxBarDiff, std::fabs(cropOutOff.at(x, y) - 64.0));
						}
					}
				}
				Assert::AreEqual(0.0, maxBarDiff, 0.0, L"cropped Apply keeps letterbox bars untouched");
				const double cropExcOff = stepExcursion(cropOutOff, 48, 80, 59, 69);
				const double cropExcOn = stepExcursion(cropOutOn, 48, 80, 59, 69);
				Assert::IsTrue(cropExcOff > 1.0, L"negative control: cropped localExtremaClamp=false overshoots 200->700 step edge");
				Assert::IsTrue(cropExcOn <= 0.1 && cropExcOn < cropExcOff, L"cropped localExtremaClamp=true bounds step-edge halo");

				// Cropped ApplyForeign (foreignCache.applyHeader[3] vs foreignCache.applyHeader[1]).
				const int FW = 64, FH = 64, fBarY0 = 8, fBarY1 = FH - 8;
				Image fStep(FW, FH, 200.0);
				for (int y = 0; y < FH; ++y)
				{
					for (int x = 0; x < FW; ++x)
						fStep.at(x, y) = (y < fBarY0 || y >= fBarY1) ? 64.0 : ((x < FW / 2) ? 200.0 : 700.0);
				}
				TexScopeGuard fTex(gpu, UploadLuma(gpu, fStep));
				Assert::IsNotNull(fTex.tex);
				const pl_rect2df fCropRect{ 0.0f, static_cast<float>(fBarY0) / static_cast<float>(FH),
					1.0f, static_cast<float>(fBarY1) / static_cast<float>(FH) };

				TextureRestore::Params pfOff = Frame(9212u, 1.8);
				pfOff.planeLines = FH;
				pfOff.picture = fCropRect;
				pfOff.localExtremaClamp = false;
				pl_frame foOff{}, foOn{};
				Assert::IsTrue(modCropOn.mod.ApplyForeign(gpu, dev.dispatch, LumaFrame(fTex.tex), pfOff, foOff),
					Wide(modCropOn.mod.LastError()).c_str());
				const Image fImgOff = downloadChecked(foOff.planes[0].texture);

				TextureRestore::Params pfOn = pfOff;
				pfOn.localExtremaClamp = true;
				Assert::IsTrue(modCropOn.mod.ApplyForeign(gpu, dev.dispatch, LumaFrame(fTex.tex), pfOn, foOn),
					Wide(modCropOn.mod.LastError()).c_str());
				Assert::AreEqual(0ull, modCropOn.mod.Failures());
				const Image fImgOn = downloadChecked(foOn.planes[0].texture);

				double fBarDiff = 0.0;
				for (int y = 0; y < FH; ++y)
				{
					if (y < fBarY0 || y >= fBarY1)
					{
						for (int x = 0; x < FW; ++x)
							fBarDiff = (std::max)(fBarDiff, std::fabs(fImgOn.at(x, y) - 64.0));
					}
				}
				Assert::AreEqual(0.0, fBarDiff, 0.0, L"cropped ApplyForeign keeps letterbox bars untouched");
				const double fExcOff = stepExcursion(fImgOff, 20, 44, 24, 40);
				const double fExcOn = stepExcursion(fImgOn, 20, 44, 24, 40);
				Assert::IsTrue(fExcOff > 1.0, L"negative control: cropped ApplyForeign localExtremaClamp=false overshoots step edge");
				Assert::IsTrue(fExcOn <= 0.1 && fExcOn < fExcOff, L"cropped ApplyForeign localExtremaClamp=true bounds step-edge halo");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreGpuSupports8Bit12Bit16BitAndFloatPlanesWithNaNScrubbing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreGpuSupports8Bit12Bit16BitAndFloatPlanesWithNaNScrubbing)
		{
			struct TexScopeGuard
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				TexScopeGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
				~TexScopeGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				TexScopeGuard(const TexScopeGuard&) = delete;
				TexScopeGuard& operator=(const TexScopeGuard&) = delete;
			};
			struct ScopedTrModule
			{
				pl_gpu gpu = nullptr;
				TextureRestore::Module mod;
				explicit ScopedTrModule(pl_gpu g) : gpu(g) {}
				~ScopedTrModule() { mod.Release(gpu); }
				ScopedTrModule(const ScopedTrModule&) = delete;
				ScopedTrModule& operator=(const ScopedTrModule&) = delete;
			};

			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create libplacebo WARP test device");
			pl_gpu gpu = dev.Gpu();

			auto downloadU16As10Bit = [&](pl_tex tex) -> Image {
				Assert::IsNotNull(tex);
				pl_tex_params rp{};
				rp.w = tex->params.w;
				rp.h = tex->params.h;
				rp.format = tex->params.format;
				rp.host_readable = true;
				rp.blit_dst = true;
				TexScopeGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex);
				pl_tex_blit_params bp{};
				bp.src = tex;
				bp.dst = readable.tex;
				Assert::IsTrue(tex->params.blit_src && readable.tex->params.blit_dst, L"pl_tex_blit requires blit_src/blit_dst");
				pl_tex_blit(gpu, &bp);
				const int nc = tex->params.format->num_components;
				std::vector<uint16_t> raw(static_cast<size_t>(rp.w) * rp.h * nc, 0u);
				pl_tex_transfer_params dp{};
				dp.tex = readable.tex;
				dp.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dp));
				Image out(rp.w, rp.h);
				for (size_t i = 0; i < out.v.size(); ++i)
					out.v[i] = raw[i * static_cast<size_t>(nc)] / 64.0;
				return out;
			};

			// 1. Multi-bit-depth parity across colorDepth in {8, 10, 12, 16} (<= 1.5 10-bit-equivalent codes).
			// Quantise test frames onto exact 8-bit code steps (multiples of 4 in 10-bit units) so all four bit depths
			// encode the identical physical signal and isolate TextureRestore's bit-depth scaling laws.
			std::mt19937 rng(9301u);
			const Image scene = Scene(kW, kH, rng, 18.0);
			auto quant8Aligned10 = [](const Image& y) -> Image {
				Image q(y.w, y.h);
				for (size_t i = 0; i < q.v.size(); ++i)
				{
					const long c8 = (std::min)(255L, (std::max)(0L, std::lround(y.v[i] / 4.0)));
					q.v[i] = static_cast<double>(c8 * 4L);
				}
				return q;
			};
			const Image in0 = quant8Aligned10(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 4.0));
			const Image in1 = quant8Aligned10(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 26.0));

			auto runBitDepth = [&](int depth) -> Image {
				const int shift = 16 - depth;
				const double scaleFrom10 = std::ldexp(1.0, depth - 10);
				const long maxCode = (1L << depth) - 1L;
				auto uploadDepth = [&](const Image& img) -> pl_tex {
					std::vector<uint16_t> buf(img.v.size());
					for (size_t i = 0; i < buf.size(); ++i)
					{
						const long c = (std::min)(maxCode, (std::max)(0L, std::lround(img.v[i] * scaleFrom10)));
						buf[i] = static_cast<uint16_t>(c << shift);
					}
					pl_tex_params tp{};
					tp.w = img.w;
					tp.h = img.h;
					tp.format = pl_find_named_fmt(gpu, "r16");
					tp.sampleable = true;
					tp.blit_src = true;
					tp.initial_data = buf.data();
					return pl_tex_create(gpu, &tp);
				};
				TexScopeGuard t0(gpu, uploadDepth(in0));
				TexScopeGuard t1(gpu, uploadDepth(in1));
				Assert::IsTrue(t0.tex != nullptr && t1.tex != nullptr);

				auto makeFrame = [&](pl_tex tex) -> pl_frame {
					pl_frame f = LumaFrame(tex);
					f.repr.bits.sample_depth = 16;
					f.repr.bits.color_depth = depth;
					f.repr.bits.bit_shift = shift;
					return f;
				};

				P11MemoRig rig(gpu);
				rig.Offer(9301u, in0, true);
				rig.Offer(9302u, in1, true);
				ScopedTrModule mod(gpu);
				TextureRestore::Params p0 = Frame(9301u, 1.8);
				TextureRestore::Params p1 = Frame(9302u, 1.8);
				p0.colorDepth = p1.colorDepth = depth;
				p0.sceneReader = p1.sceneReader = &NoCutReader;
				p0.memo = p1.memo = &rig.memo;
				pl_frame o0{}, o1{};
				Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, makeFrame(t0.tex), p0, o0), Wide(mod.mod.LastError()).c_str());
				Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, makeFrame(t1.tex), p1, o1), Wide(mod.mod.LastError()).c_str());
				Assert::AreEqual(0ull, mod.mod.Failures());
				return downloadU16As10Bit(o1.planes[0].texture);
			};

			const Image out10 = runBitDepth(10);
			Assert::IsTrue(MaxAbsDiff(out10, in1) > 1.0, L"non-vacuous: 10-bit reference actively restores > 1.0 code");
			for (int depth : { 8, 12, 16 })
			{
				const Image outD = runBitDepth(depth);
				const double diff = MaxAbsDiff(outD, out10);
				Assert::IsTrue(diff <= 1.5, (L"colorDepth=" + std::to_wstring(depth) + L" parity vs 10-bit exceeded 1.5 codes: " + std::to_wstring(diff)).c_str());
			}

			// 2. PL_FMT_FLOAT (r32f) plane with injected NaN and +Inf texels on BOTH stage-0 P11 and rebased localSplit
			//    (where canReuseLocalLow == false forces TextureRestore's own tr_finite low-band pass): 100% finite output.
			pl_fmt r32f = pl_find_named_fmt(gpu, "r32f");
			Assert::IsNotNull(r32f, L"r32f format must exist on WARP/D3D11");
			Assert::IsTrue(r32f->type == PL_FMT_FLOAT);

			auto uploadFloatLuma = [&](const Image& img, bool injectNonFinite) -> pl_tex {
				std::vector<float> buf(img.v.size());
				for (size_t i = 0; i < buf.size(); ++i)
					buf[i] = static_cast<float>(img.v[i] / 1023.0);
				if (injectNonFinite)
				{
					buf[static_cast<size_t>(20) * img.w + 30] = std::numeric_limits<float>::quiet_NaN();
					buf[static_cast<size_t>(60) * img.w + 90] = std::numeric_limits<float>::infinity();
					buf[static_cast<size_t>(95) * img.w + 180] = -std::numeric_limits<float>::infinity();
				}
				pl_tex_params tp{};
				tp.w = img.w;
				tp.h = img.h;
				tp.format = r32f;
				tp.sampleable = true;
				tp.blit_src = true;
				tp.initial_data = buf.data();
				return pl_tex_create(gpu, &tp);
			};

			auto floatFrame = [](pl_tex tex) -> pl_frame {
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = tex;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 32;
				f.repr.bits.color_depth = 10;
				f.repr.bits.bit_shift = 0;
				f.color = pl_color_space_bt709;
				return f;
			};

			auto downloadFloatChecked = [&](pl_tex tex) -> std::vector<float> {
				Assert::IsNotNull(tex);
				Assert::IsTrue(tex->params.format->type == PL_FMT_FLOAT, L"float input must stay PL_FMT_FLOAT on output");
				pl_tex_params rp{};
				rp.w = tex->params.w;
				rp.h = tex->params.h;
				rp.format = tex->params.format;
				rp.host_readable = true;
				rp.blit_dst = true;
				TexScopeGuard readable(gpu, pl_tex_create(gpu, &rp));
				Assert::IsNotNull(readable.tex);
				pl_tex_blit_params bp{};
				bp.src = tex;
				bp.dst = readable.tex;
				Assert::IsTrue(tex->params.blit_src && readable.tex->params.blit_dst, L"pl_tex_blit requires blit_src/blit_dst");
				pl_tex_blit(gpu, &bp);
				const int nc = tex->params.format->num_components;
				std::vector<float> raw(static_cast<size_t>(rp.w) * rp.h * nc, std::numeric_limits<float>::quiet_NaN());
				pl_tex_transfer_params dp{};
				dp.tex = readable.tex;
				dp.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &dp));
				std::vector<float> lumaOut(static_cast<size_t>(rp.w) * rp.h);
				for (size_t i = 0; i < lumaOut.size(); ++i)
					lumaOut[i] = raw[i * static_cast<size_t>(nc)];
				return lumaOut;
			};

			TexScopeGuard ft0(gpu, uploadFloatLuma(in0, false));
			TexScopeGuard ft1Poison(gpu, uploadFloatLuma(in1, true));
			Assert::IsTrue(ft0.tex != nullptr && ft1Poison.tex != nullptr);

			// (a) Stage-0 P11 path on r32f with NaN/+Inf/-Inf texels.
			{
				P11MemoRig rigF(gpu);
				rigF.Offer(9311u, in0, true);
				rigF.Offer(9312u, in1, true);
				ScopedTrModule modF(gpu);
				TextureRestore::Params p0 = Frame(9311u, 1.8);
				TextureRestore::Params p1 = Frame(9312u, 1.8);
				p0.sceneReader = p1.sceneReader = &NoCutReader;
				p0.memo = p1.memo = &rigF.memo;
				pl_frame o0{}, o1{};
				Assert::IsTrue(modF.mod.Apply(gpu, dev.dispatch, floatFrame(ft0.tex), p0, o0), Wide(modF.mod.LastError()).c_str());
				Assert::IsTrue(modF.mod.Apply(gpu, dev.dispatch, floatFrame(ft1Poison.tex), p1, o1), Wide(modF.mod.LastError()).c_str());
				Assert::AreEqual(0ull, modF.mod.Failures());
				const std::vector<float> got = downloadFloatChecked(o1.planes[0].texture);
				size_t nonFiniteCount = 0;
				double maxCleanRestoreCodes = 0.0;
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const float v = got[static_cast<size_t>(y) * kW + x];
						if (!std::isfinite(v))
							++nonFiniteCount;
						else if (std::abs(x - 30) > 8 && std::abs(x - 90) > 8 && std::abs(x - 180) > 8)
							maxCleanRestoreCodes = (std::max)(maxCleanRestoreCodes, std::fabs(static_cast<double>(v) * 1023.0 - in1.at(x, y)));
					}
				}
				Assert::AreEqual(size_t{ 0 }, nonFiniteCount, L"tr_finite scrubs all NaN/Inf texels on r32f P11 path");
				Assert::IsTrue(maxCleanRestoreCodes > 1.0, L"clean regions of r32f plane still actively restore detail");
			}

			// (b) Rebased localSplit path on r32f (canReuseLocalLow == false at TextureRestore.cpp:1458).
			{
				ScopedTrModule modRebasedF(gpu);
				TextureRestore::Params p0 = Frame(9321u, 1.8);
				TextureRestore::Params p1 = Frame(9322u, 1.8);
				p0.sceneReader = p1.sceneReader = &NoCutReader;
				p0.fieldScale = p0.fieldScaleX = 0.5;
				p1.fieldScale = p1.fieldScaleX = 0.5;
				pl_frame o0{}, o1{};
				Assert::IsTrue(modRebasedF.mod.Apply(gpu, dev.dispatch, floatFrame(ft0.tex), p0, o0, true), Wide(modRebasedF.mod.LastError()).c_str());
				Assert::IsTrue(modRebasedF.mod.Apply(gpu, dev.dispatch, floatFrame(ft1Poison.tex), p1, o1, true), Wide(modRebasedF.mod.LastError()).c_str());
				Assert::AreEqual(2ull, modRebasedF.mod.LocalSplitRuns(), L"rebased r32f plane executes on-plane localSplit with canReuseLocalLow==false");
				Assert::AreEqual(0ull, modRebasedF.mod.Failures());
				const std::vector<float> gotRebased = downloadFloatChecked(o1.planes[0].texture);
				size_t nonFiniteCount = 0;
				for (float v : gotRebased)
					if (!std::isfinite(v))
						++nonFiniteCount;
				Assert::AreEqual(size_t{ 0 }, nonFiniteCount, L"canReuseLocalLow==false + tr_finite produces 100% finite r32f output");
			}
		}
	};
}

// Shared unit U2 (RP-22): verify TextureRestore's full-res and half-res Gaussian taps against closed-form
// analytical kernel invariants (3-sigma / 3.5-sigma support, exact half-res variance contraction, unit sum,
// even symmetry, exact Gaussian log-ratio, and GLSL serialization) instead of frozen private copies.
namespace TextureRestoreBandFromBaseNs
{
	TEST_CLASS(TextureRestoreBandFromBaseIdentityTests)
	{
	public:
		TEST_METHOD(FullResolutionRadiusAndWeightSatisfyGaussianInvariants)
		{
			std::vector<double> scales;
			for (double s = 1.0; s <= 4.0001; s += 0.0625) scales.push_back(s);
			for (double lines : { 480.0, 1080.0, 2160.0, 3240.0, 4320.0, 8640.0 }) scales.push_back(TextureRestore::Scale(lines));
			for (double scale : scales)
			{
				const double sigma = VpUnit::BandFromBase::kSigmaFine * scale;
				const int r = TextureRestore::Radius1(scale);
				Assert::AreEqual((std::max)(1, static_cast<int>(std::ceil(3.0 * sigma - 1e-9))), r, L"3-sigma full-res radius");
				const double w0 = TextureRestore::Weight1(0, scale);
				Assert::IsTrue(w0 > 0.0 && w0 < 1.0, L"interior centre tap");
				double sum = 0.0, prev = w0 + 1.0;
				for (int k = 0; k <= r; ++k)
				{
					const double wp = TextureRestore::Weight1(k, scale);
					const double wm = TextureRestore::Weight1(-k, scale);
					Assert::AreEqual(wp, wm, 0.0, L"exact symmetry w1(-k) == w1(k)");
					Assert::IsTrue(wp > 0.0 && wp < prev, L"strictly positive monotonic decay");
					Assert::AreEqual(std::exp(-0.5 * static_cast<double>(k * k) / (sigma * sigma)), wp / w0, 1e-12,
						L"exact analytical Gaussian ratio");
					sum += (k == 0 ? wp : 2.0 * wp);
					prev = wp;
				}
				Assert::AreEqual(1.0, sum, 1e-12, L"unit-sum DC preservation");
			}
		}

		TEST_METHOD(HalfResolutionSigmaRadiusAndWeightSatisfyGaussianInvariants)
		{
			for (double scale : { 1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 4.0 })
				for (double base : { VpUnit::BandFromBase::kSigmaBase, VpUnit::BandFromBase::kSigmaLow })
				{
					const double sigma = base * scale;
					const double hs = TextureRestore::HalfSigma(sigma);
					// Variance conservation across 2x2 box downsample (variance 1/4) + 2x grid decimation:
					// (2 * hs)^2 + 0.25 == sigma^2  <=>  hs == sqrt(sigma^2 - 0.25) / 2.
					Assert::AreEqual(sigma * sigma, 4.0 * hs * hs + 0.25, 1e-12, L"exact half-res variance conservation");
					const int r = TextureRestore::HalfRadius(sigma);
					Assert::AreEqual((std::max)(1, static_cast<int>(std::ceil(3.5 * hs - 1e-9))), r, L"3.5-sigma half-res radius");
					const double w0 = TextureRestore::HalfWeight(0, sigma);
					double sum = 0.0, prev = w0 + 1.0;
					for (int k = 0; k <= r; ++k)
					{
						const double wp = TextureRestore::HalfWeight(k, sigma);
						const double wm = TextureRestore::HalfWeight(-k, sigma);
						Assert::AreEqual(wp, wm, 0.0, L"exact symmetry wh(-k) == wh(k)");
						Assert::IsTrue(wp > 0.0 && wp < prev, L"strictly positive monotonic decay");
						Assert::AreEqual(std::exp(-0.5 * static_cast<double>(k * k) / (hs * hs)), wp / w0, 1e-12,
							L"exact analytical half-res Gaussian ratio");
						sum += (k == 0 ? wp : 2.0 * wp);
						prev = wp;
					}
					Assert::AreEqual(1.0, sum, 1e-12, L"half-res unit-sum DC preservation");
				}
		}

		TEST_METHOD(EmittedWeightTablesSerializeNormalizedSymmetricTaps)
		{
			auto verifyTable = [](const std::string& emitted, int r, auto&& weightOf) {
				const size_t ctor = emitted.find("float[");
				const size_t open = ctor != std::string::npos ? emitted.find('(', ctor) : std::string::npos;
				const size_t close = open != std::string::npos ? emitted.find(')', open) : std::string::npos;
				Assert::IsTrue(open != std::string::npos && close != std::string::npos && close > open, L"well-formed GLSL ConstArray");
				std::vector<double> parsed;
				size_t pos = open + 1;
				while (pos < close)
				{
					while (pos < close && (emitted[pos] == ' ' || emitted[pos] == ',' || emitted[pos] == '\n' || emitted[pos] == '\r')) ++pos;
					if (pos >= close) break;
					char* end = nullptr;
					const double v = std::strtod(emitted.c_str() + pos, &end);
					Assert::IsTrue(end != emitted.c_str() + pos && std::isfinite(v), L"finite float tap");
					parsed.push_back(v);
					pos = static_cast<size_t>(end - emitted.c_str());
					if (pos < close && emitted[pos] == 'f') ++pos;
				}
				Assert::AreEqual(static_cast<size_t>(2 * r + 1), parsed.size(), L"exact tap count");
				double sum = 0.0;
				for (int i = 0; i <= 2 * r; ++i)
				{
					Assert::AreEqual(weightOf(i - r), parsed[static_cast<size_t>(i)], 1e-6, L"tap serialization accuracy");
					Assert::AreEqual(parsed[static_cast<size_t>(i)], parsed[static_cast<size_t>(2 * r - i)], 1e-7, L"tap symmetry");
					sum += parsed[static_cast<size_t>(i)];
				}
				Assert::AreEqual(1.0, sum, 1e-5, L"serialized taps sum to 1");
			};
			for (double scale : { 1.0, 1.5, 2.0, 2.5 })
			{
				const int r1 = TextureRestore::Radius1(scale);
				verifyTable(
					VpvGpu::ConstArray("w", 2 * r1 + 1, [&](int k) { return TextureRestore::Weight1(k - r1, scale); }),
					r1, [&](int k) { return TextureRestore::Weight1(k, scale); });
				for (double base : { VpUnit::BandFromBase::kSigmaBase, VpUnit::BandFromBase::kSigmaLow })
				{
					const double sigma = base * scale;
					const int rh = TextureRestore::HalfRadius(sigma);
					verifyTable(
						VpvGpu::ConstArray("w", 2 * rh + 1, [&](int k) { return TextureRestore::HalfWeight(k - rh, sigma); }),
						rh, [&](int k) { return TextureRestore::HalfWeight(k, sigma); });
				}
			}
		}

		// W23-B3 M2#2 / M1 (U2 B4 CPU BandMemo): TextureRestore::AcquireFineCpuBand and AcquireHalfCpuBand
		// (factor=3.5, eps=1e-9 via BandMemo bit 6) hit kBandMemo once per key, cache on repeat, and match
		// independent BlurTaps bit-for-bit; unencodable factor=5.0 fails BandMemo::Encodable and declines visibly.
		TEST_METHOD(TextureRestoreCpuBandAcquireAndFactor35VisibleFallback)
		{
			namespace BFB = VpUnit::BandFromBase;
			namespace GB = Vpv::GrainBand;
			using Reg = VpSkeleton::SkeletonMemo::Registration;

			const int W = 64, H = 48;
			const int HW = (W + 1) / 2, HH = (H + 1) / 2;
			const size_t nFull = static_cast<size_t>(W) * H;
			const size_t nHalf = static_cast<size_t>(HW) * HH;

			std::vector<float> fullPlane(nFull, 0.0f);
			uint32_t rng = 0x9e3779b9u;
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					rng = rng * 1664525u + 1013904223u;
					const float noise = (static_cast<float>((rng >> 8) & 1023u) / 1023.0f - 0.5f) * 0.22f;
					const float box = (x >= 18 && x < 46 && y >= 10 && y < 38) ? 0.45f : 0.12f;
					fullPlane[static_cast<size_t>(y) * W + x] = (std::min)(1.0f, (std::max)(0.0f, box + noise));
				}

			std::vector<uint16_t> halfU16(nHalf, 0u);
			std::vector<float> halfFloat(nHalf, 0.0f);
			constexpr float kInvU16Max = 1.0f / 65535.0f;
			for (int y = 0; y < HH; ++y)
				for (int x = 0; x < HW; ++x)
				{
					const float avg = 0.25f * (fullPlane[static_cast<size_t>(2 * y) * W + 2 * x]
						+ fullPlane[static_cast<size_t>(2 * y) * W + 2 * x + 1]
						+ fullPlane[static_cast<size_t>(2 * y + 1) * W + 2 * x]
						+ fullPlane[static_cast<size_t>(2 * y + 1) * W + 2 * x + 1]);
					const uint16_t u = static_cast<uint16_t>(std::lround(avg * 65535.0f));
					halfU16[static_cast<size_t>(y) * HW + x] = u;
					halfFloat[static_cast<size_t>(y) * HW + x] = static_cast<float>(u) * kInvU16Max;
				}

			VpSkeleton::SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			const uint64_t kSeq = 60u;
			VpSkeleton::OwnerFill p13Cpu;
			p13Cpu.frameScoped = true;
			p13Cpu.renderThreadOnly = false;
			p13Cpu.fill = [&fullPlane, kSeq](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				if (req.seq != kSeq) return false;
				out.bytes.resize(fullPlane.size() * sizeof(float));
				std::memcpy(out.bytes.data(), fullPlane.data(), out.bytes.size());
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP13SourceRing), std::move(p13Cpu)) == Reg::Registered);

			VpSkeleton::OwnerFill p1Cpu;
			p1Cpu.frameScoped = true;
			p1Cpu.renderThreadOnly = false;
			p1Cpu.fill = [&halfU16, kSeq](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				if (req.seq != kSeq) return false;
				out.bytes.resize(halfU16.size() * sizeof(uint16_t));
				std::memcpy(out.bytes.data(), halfU16.data(), out.bytes.size());
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP1HalfLuma, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP1HalfLuma), std::move(p1Cpu)) == Reg::Registered);

			const std::shared_ptr<GB::Counters> counters = std::make_shared<GB::Counters>();
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kBandMemo, VpSkeleton::AcquireForm::Cpu,
				GB::kBandMemoUnit, GB::MakeBandMemoCpuOwnerFill(counters)) == Reg::Registered);

			// 1. AcquireFineCpuBand: memo hit, single compute, bit-exact parity with independent BlurTaps.
			std::vector<float> fineRef;
			const std::vector<float> fineTaps = BFB::Taps<float>(BFB::kSigmaFine, 3.0, true, 0.0);
			BFB::BlurTaps<float>(fullPlane, fineRef, W, H, fineTaps, BFB::EdgeMode::Replicate);

			const TextureRestore::CpuBandResult fineMemo = TextureRestore::AcquireFineCpuBand(fullPlane, W, H, 1.0, &memo, kSeq);
			Assert::IsTrue(fineMemo.fromBandMemo && fineMemo.fallbackReason.empty(), L"AcquireFineCpuBand hits kBandMemo");
			Assert::AreEqual(uint64_t(1), counters->fills.load(), L"fine band computed once");
			Assert::IsTrue(std::memcmp(fineMemo.samples.data(), fineRef.data(), fineRef.size() * sizeof(float)) == 0,
				L"AcquireFineCpuBand matches independent BlurTaps bit-for-bit");

			const TextureRestore::CpuBandResult fineRepeat = TextureRestore::AcquireFineCpuBand(fullPlane, W, H, 1.0, &memo, kSeq);
			Assert::AreEqual(uint64_t(1), counters->fills.load(), L"repeated AcquireFineCpuBand reuses memo");
			Assert::IsTrue(fineRepeat.fromBandMemo && fineRepeat.fallbackReason.empty());

			// Negative controls for AcquireFineCpuBand: memo=nullptr, seq=0, unregistered memo visibly report fallback.
			VpSkeleton::SkeletonMemo emptyMemo;
			emptyMemo.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			const TextureRestore::CpuBandResult fineNull = TextureRestore::AcquireFineCpuBand(fullPlane, W, H, 1.0, nullptr, kSeq);
			const TextureRestore::CpuBandResult fineUnkeyed = TextureRestore::AcquireFineCpuBand(fullPlane, W, H, 1.0, &memo, 0u);
			const TextureRestore::CpuBandResult fineUnreg = TextureRestore::AcquireFineCpuBand(fullPlane, W, H, 1.0, &emptyMemo, kSeq);
			Assert::IsFalse(fineNull.fromBandMemo || fineNull.fallbackReason.empty(), L"fine memo=nullptr visible fallback");
			Assert::IsFalse(fineUnkeyed.fromBandMemo || fineUnkeyed.fallbackReason.empty(), L"fine seq=0 visible fallback");
			Assert::IsFalse(fineUnreg.fromBandMemo || fineUnreg.fallbackReason.empty(), L"fine unregistered visible fallback");
			Assert::IsTrue(std::memcmp(fineNull.samples.data(), fineRef.data(), fineRef.size() * sizeof(float)) == 0, L"fine fallback bit-exact");

			// 2. AcquireHalfCpuBand (factor=3.5, eps=1e-9, encoded in BandMemo bit 6): hits kBandMemo once per
			//    sigma key, caches on repeat, matches independent BlurTaps bit-for-bit, and visibly falls back when memo=nullptr.
			uint64_t expectedFills = 1u;
			for (double fullSigma : { VpUnit::BandFromBase::kSigmaBase, VpUnit::BandFromBase::kSigmaLow })
			{
				const TextureRestore::CpuBandResult halfRes = TextureRestore::AcquireHalfCpuBand(halfFloat, HW, HH, fullSigma, &memo, kSeq);
				Assert::IsTrue(halfRes.fromBandMemo && halfRes.fallbackReason.empty(),
					L"factor=3.5 half band hits kBandMemo via bit-6 codec extension");
				++expectedFills;
				Assert::AreEqual(expectedFills, counters->fills.load(), L"half band computed once per distinct sigma");

				const TextureRestore::CpuBandResult halfRepeat = TextureRestore::AcquireHalfCpuBand(halfFloat, HW, HH, fullSigma, &memo, kSeq);
				Assert::IsTrue(halfRepeat.fromBandMemo && halfRepeat.fallbackReason.empty(), L"repeat half band hits cached kBandMemo");
				Assert::AreEqual(expectedFills, counters->fills.load(), L"repeat half band reuses memo without recompute");

				const int rh = TextureRestore::HalfRadius(fullSigma);
				std::vector<float> halfTaps(static_cast<size_t>(2 * rh + 1));
				for (int i = -rh; i <= rh; ++i)
					halfTaps[static_cast<size_t>(i + rh)] = static_cast<float>(TextureRestore::HalfWeight(i, fullSigma));
				std::vector<float> halfRef;
				BFB::BlurTaps<float>(halfFloat, halfRef, HW, HH, halfTaps, BFB::EdgeMode::Replicate);

				// Memo owner fill decodes the canonical 1e-6 micro-pixel VariantKey sigma (ToVariant -> FromVariant).
				VpUnit::BandMemo::BandKey rawHalfKey;
				rawHalfKey.resolution = VpUnit::BandMemo::Stage::Half;
				rawHalfKey.width = static_cast<uint32_t>(HW);
				rawHalfKey.height = static_cast<uint32_t>(HH);
				rawHalfKey.sigmaPx = BFB::HalfSigma(fullSigma);
				rawHalfKey.law = VpUnit::BandMemo::Law::Taps;
				rawHalfKey.edge = BFB::EdgeMode::Replicate;
				rawHalfKey.factor = 3.5;
				rawHalfKey.minOne = true;
				rawHalfKey.eps = 1e-9;
				VpUnit::BandMemo::BandKey canonHalfKey;
				Assert::IsTrue(VpUnit::BandMemo::FromVariant(VpUnit::BandMemo::ToVariant(rawHalfKey), &canonHalfKey),
					L"canonical VariantKey round-trip for factor=3.5 half band");
				const std::vector<float> halfMemoRef = VpUnit::BandMemo::CpuBand<float>(halfFloat, HW, HH, canonHalfKey);
				Assert::IsFalse(halfMemoRef.empty(),
					L"independent CpuBand reference on canonical VariantKey");

				Assert::AreEqual(halfMemoRef.size(), halfRes.samples.size());
				Assert::IsTrue(std::memcmp(halfRes.samples.data(), halfMemoRef.data(), halfMemoRef.size() * sizeof(float)) == 0,
					L"AcquireHalfCpuBand memo hit matches canonical VariantKey CpuBand bit-for-bit");
				Assert::IsTrue(std::memcmp(halfRepeat.samples.data(), halfMemoRef.data(), halfMemoRef.size() * sizeof(float)) == 0,
					L"AcquireHalfCpuBand cached repeat matches canonical VariantKey CpuBand bit-for-bit");
				float maxQuantDiff = 0.0f;
				for (size_t i = 0; i < halfRef.size(); ++i)
					maxQuantDiff = (std::max)(maxQuantDiff, std::fabs(halfRes.samples[i] - halfRef[i]));
				Assert::IsTrue(maxQuantDiff < 1e-6f,
					L"canonical 1e-6 micro-pixel sigma quantization agrees with unquantized HalfWeight within 1e-6");

				const TextureRestore::CpuBandResult halfNull = TextureRestore::AcquireHalfCpuBand(halfFloat, HW, HH, fullSigma, nullptr, kSeq);
				Assert::IsFalse(halfNull.fromBandMemo || halfNull.fallbackReason.empty(), L"half memo=nullptr visible fallback");
				Assert::IsTrue(std::memcmp(halfNull.samples.data(), halfRef.data(), halfRef.size() * sizeof(float)) == 0,
					L"half memo=nullptr fallback matches independent BlurTaps bit-for-bit");

				// Non-vacuity negative control: raw unblurred halfFloat diverges substantially from blurred band.
				float maxHalfDiff = 0.0f;
				for (size_t i = 0; i < nHalf; ++i)
					maxHalfDiff = (std::max)(maxHalfDiff, std::fabs(halfRes.samples[i] - halfFloat[i]));
				Assert::IsTrue(maxHalfDiff > 0.05f, L"negative control: half-res blur materially transforms input");
			}

			// 3. Negative control: unencodable factor=5.0 is rejected by BandMemo::Encodable and visibly declined on Acquire.
			{
				VpUnit::BandMemo::BandKey badKey;
				badKey.resolution = VpUnit::BandMemo::Stage::Half;
				badKey.width = static_cast<uint32_t>(HW);
				badKey.height = static_cast<uint32_t>(HH);
				badKey.sigmaPx = BFB::HalfSigma(VpUnit::BandFromBase::kSigmaBase);
				badKey.law = VpUnit::BandMemo::Law::Taps;
				badKey.edge = BFB::EdgeMode::Replicate;
				badKey.factor = 5.0;
				badKey.minOne = true;
				badKey.eps = 1e-9;
				Assert::IsFalse(VpUnit::BandMemo::Encodable(badKey), L"negative control: factor=5.0 is outside BandMemo codec");
				const VpSkeleton::VariantKey badVar = VpUnit::BandMemo::ToVariant(badKey);
				Assert::IsFalse(VpUnit::BandMemo::FromVariant(badVar, nullptr), L"unencodable ToVariant does not decode");
				const VpSkeleton::AcquireResult badAcq = memo.Acquire(VpSkeleton::kBandMemo, kSeq, VpSkeleton::AcquireForm::Cpu, badVar);
				Assert::IsFalse(badAcq.Ok(), L"Acquire on unencodable factor=5.0 key declines");
				Assert::IsFalse(memo.LastCause(VpSkeleton::kBandMemo).empty(), L"unencodable Acquire decline reason is visible");
				Assert::AreEqual(expectedFills, counters->fills.load(), L"declined key never increments BandMemo fills");

				// Also verify an out-of-range encoded factor index (fi=5: bits 3..4 = 1, bit 6 = 1) is rejected on Acquire.
				VpUnit::BandMemo::BandKey validKey = badKey;
				validKey.factor = 3.5;
				Assert::IsTrue(VpUnit::BandMemo::Encodable(validKey), L"factor=3.5 is encodable");
				VpSkeleton::VariantKey badIdxVar = VpUnit::BandMemo::ToVariant(validKey);
				badIdxVar.param1 = static_cast<uint16_t>((badIdxVar.param1 & ~uint16_t(0x58u)) | uint16_t((1u << 3) | 64u));
				Assert::IsFalse(VpUnit::BandMemo::FromVariant(badIdxVar, nullptr), L"out-of-range factor index 5 fails FromVariant");
				const VpSkeleton::AcquireResult badIdxAcq = memo.Acquire(VpSkeleton::kBandMemo, kSeq, VpSkeleton::AcquireForm::Cpu, badIdxVar);
				Assert::IsFalse(badIdxAcq.Ok(), L"Acquire with out-of-range factor index visibly declines");
				Assert::IsFalse(memo.LastCause(VpSkeleton::kBandMemo).empty(), L"out-of-range factor decline reason is visible");
				Assert::AreEqual(expectedFills, counters->fills.load(), L"out-of-range factor never increments fills");
			}
		}
	};
}

// ---- P-TD E4 (ptd-spec.md; owner 12-05: grain may deviate only by a small measured amount, bounded +/-10 %, shown
// invisible at viewing distance). Kind (a): PRODUCTION GPU texture_restore on the test device (WARP; sweep 03 N8:
// never the CPU model), APIs of c9a7edae8 only. RED at c9a7edae8: the grain-part gain gG is capped only by the user cap.
namespace TextureRestorePtdE4Ns
{
	using namespace TextureRestoreTestsNs;
	using VpvTestSupport::GrainGainProjection::Rect;
	using VpvTestSupport::GrainGainProjection::GainEstimate;

	// Owner 12-05 (ptd-spec.md E4 / DECISIONS): +/-10 % grain-gain bound.
	constexpr double kOwnerGrainGainBound = 0.10;

	TEST_CLASS(TextureRestorePtdE4GpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(PtdE4_TextureRestoreGpuGrainGainWithinOwnerBoundAndInvisible)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PtdE4_TextureRestoreGpuGrainGainWithinOwnerBoundAndInvisible)
		{
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			std::mt19937 rng(12051u);
			// Tiles: pure grain (flat), grain over strong mid-band texture, grain over a defocused area (3 px blur).
			const Image tex = Scene(kW, kH, rng, 14.0);
			const Image defocused = Blur(tex, 3.0);
			Image picture(kW, kH, 500.0);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 80; x < kW; ++x)
					picture.at(x, y) = x < 168 ? tex.at(x, y) : defocused.at(x, y);
			}
			const Rect tiles[3] = { { 16, 16, 64, 112 }, { 104, 16, 152, 112 }, { 192, 16, 240, 112 } };
			const char* tileNames[3] = { "pure grain", "grain over mid-band texture", "grain over defocus" };
			const double sigma = 2.0 * kCode8;   // 2 8-bit codes of white grain
			// Peak-held reference frame with 2x the grain energy (spec) and 6x (the case that reaches the user cap 2.0).
			for (double refEnergy : { 2.0, 6.0 })
			{
				P11MemoRig p11Rig(gpu);
				ScopedTrModule module(gpu);
				Image prevIn, prevOut;
				double corrIn = 0.0;
				double corrOut = 0.0;
				int pairs = 0;
				double worstDev = 0.0;
				int changedFrames = 0;
				std::string worstText;
				VpvTestSupport::GrainVisibility::SdrPqVisibilityGate visGate;
				double maxBound = 0.0;
				double maxOut = 0.0;
				std::string boundText;
				std::string outText;
				for (int t = 0; t < 7; ++t)
				{
					const Image g = Grain(kW, kH, sigma, false, rng);
					Image src;
					if (t == 0)
					{
						Image gRef = g;
						for (double& v : gRef.v)
							v *= std::sqrt(refEnergy);
						src = Quantised(Sum(picture, gRef));
					}
					else if (t < 6)
					{
						src = Quantised(Sum(picture, g));
					}
					else
					{
						src = Image(kW, kH, 400.0);   // flat after grainy: nothing to scale
					}
					TexScopeGuard inTex(gpu, UploadLuma(gpu, src));
					Assert::IsNotNull(inTex.tex);
					TextureRestore::Params p = Frame(12000 + static_cast<uint64_t>(t), TextureRestore::kCapMax);
					p11Rig.Offer(p.sequence, src);
					p.memo = &p11Rig.memo;
					p.sceneReader = &NoCutReader;
					pl_frame out{};
					const bool ok = module.mod.Apply(gpu, dev.dispatch, LumaFrame(inTex.tex), p, out);
					Assert::IsTrue(ok, Wide(module.mod.LastError()).c_str());
					const Image res = Download(gpu, out.planes[0].texture);
					if (t == 6)
					{
						Assert::AreEqual(0.0, MaxAbsDiff(res, src), L"E4: a flat frame after grainy frames is output bit-exact");
						continue;
					}
					if (t == 0)
						continue;
					// Engagement (fail closed): the stage really ran on this frame and changed the picture.
					if (MaxAbsDiff(res, src) > 0.0)
						++changedFrames;
					for (int k = 0; k < 3; ++k)
					{
						const GainEstimate e = VpvTestSupport::GrainGainProjection::ProjectGrainGain(src, res, g, tiles[k]);
						const double excess = std::fabs(e.gain - 1.0) - 3.0 * e.se;
						char text[256];
						snprintf(text, sizeof(text), "E4 TR ref energy x%.0f frame %d %s: grain gain %.4f (se %.4f)",
							refEnergy, t, tileNames[k], e.gain, e.se);
						Logger::WriteMessage(text);
						if (excess > worstDev)
						{
							worstDev = excess;
							worstText = text;
						}
					}
					if (t > 1)
					{
						corrIn += VpvTestSupport::GrainGainProjection::Corr(src, picture, prevIn, picture, tiles[0]);
						corrOut += VpvTestSupport::GrainGainProjection::Corr(res, picture, prevOut, picture, tiles[0]);
						++pairs;
					}
					prevIn = src;
					prevOut = res;

					// Visibility of the output's grain change on the pure-grain tile, after vs source, both distances.
					using namespace VpvTestSupport::GrainVisibility;
					const Rect& r0 = tiles[0];
					const int cw = r0.x1 - r0.x0;
					const int chh = r0.y1 - r0.y0;
					const std::vector<double> a = VpvTestSupport::GrainGainProjection::Crop(res, r0);
					const std::vector<double> s0 = VpvTestSupport::GrainGainProjection::Crop(src, r0);
					Image loud = src;
					Image bound = src;
					for (size_t i = 0; i < loud.v.size(); ++i)
					{
						loud.v[i] += 0.5 * g.v[i];
						bound.v[i] += kOwnerGrainGainBound * g.v[i];
					}
					const std::vector<double> l0 = VpvTestSupport::GrainGainProjection::Crop(loud, r0);
					const std::vector<double> b0 = VpvTestSupport::GrainGainProjection::Crop(bound, r0);
					const double dists[2][2] = { { kUhdLines, kUhdHeights }, { kHdLines, kHdHeights } };
					for (int di = 0; di < 2; ++di)
					{
						const double* dd = dists[di];
						const DualTransferResult vOut = PooledDeltaEBoth(a, s0, cw, chh, dd[0], dd[1]);
						const DualTransferResult vLoud = PooledDeltaEBoth(l0, s0, cw, chh, dd[0], dd[1]);
						const DualTransferResult vBound = PooledDeltaEBoth(b0, s0, cw, chh, dd[0], dd[1]);
						for (Transfer tr : { Transfer::SdrBt1886_100, Transfer::PqHdr1000 })
						{
							const bool sdr = tr == Transfer::SdrBt1886_100;
							const VisibilityResult& o = sdr ? vOut.sdr : vOut.pq;
							const VisibilityResult& lo = sdr ? vLoud.sdr : vLoud.pq;
							const VisibilityResult& bo = sdr ? vBound.sdr : vBound.pq;
							char vt[256];
							snprintf(vt, sizeof(vt), "E4 TR %s %.0f lines @%.1fH frame %d: p99 dE ITP out %.4f, +10%% grain %.4f, +50%% grain %.4f",
								TransferName(tr), dd[0], dd[1], t, o.p99, bo.p99, lo.p99);
							Logger::WriteMessage(vt);
							if (bo.p99 > maxBound)
							{
								maxBound = bo.p99;
								boundText = vt;
							}
							if (o.p99 > maxOut)
							{
								maxOut = o.p99;
								outText = vt;
							}
						}
						char where[64];
						snprintf(where, sizeof(where), "%.0f lines @%.1fH frame %d", dd[0], dd[1], t);
						visGate.Add(di, where, vOut, vLoud, &vBound);
					}
				}
				// Engagement (fail closed): the stage really ran and changed at least one grainy frame.
				Assert::IsTrue(changedFrames > 0, L"E4 engagement: texture_restore left every frame untouched");
				corrIn /= (std::max)(pairs, 1);
				corrOut /= (std::max)(pairs, 1);
				const double nTile = static_cast<double>((tiles[0].x1 - tiles[0].x0) * (tiles[0].y1 - tiles[0].y0));
				char ct[200];
				snprintf(ct, sizeof(ct), "E4 TR ref x%.0f: lag-1 grain correlation in %.4f out %.4f", refEnergy, corrIn, corrOut);
				Logger::WriteMessage(ct);
				// Lag-1: the output grain is not smoothed over time (3-sigma sampling bound of a correlation estimate, 1/sqrt(n)).
				Assert::IsTrue(corrOut <= corrIn + 3.0 / std::sqrt(nTile), Wide(ct).c_str());
				// Train review R3 s9: PQ must discriminate at both distances; the SDR 1.5x control is informational only.
				Logger::WriteMessage(visGate.SdrControlInfo("E4 TR").c_str());
				const std::string discFail = visGate.DiscriminationFailure("E4 TR");
				if (!discFail.empty())
					Assert::Fail(Wide(discFail).c_str());
				// The defect: grain amplitude after / source within the owner's +/-10 % (+ 3 se projection noise).
				Assert::IsTrue(worstDev <= kOwnerGrainGainBound, Wide("E4 grain gain outside +/-10 %: " + worstText).c_str());
				// Owner rule: the bounded deviation is invisible (calibration: the +10 % bound itself; then the output).
				Assert::IsTrue(maxBound < VpvTestSupport::GrainVisibility::kOneJndDeltaEItp,
					Wide("E4: the owner +10% grain bound is visible: " + boundText).c_str());
				Assert::IsTrue(maxOut < VpvTestSupport::GrainVisibility::kOneJndDeltaEItp, Wide("E4: output grain change visible: " + outText).c_str());
				// R3 s9 asserts 2 and 3: the PQ leg stands for SDR only if SDR dE <= PQ dE everywhere and SDR's own p99 < 1 JND.
				const std::string domFail = visGate.DominanceFailure("E4 TR");
				Assert::IsTrue(domFail.empty(), Wide(domFail).c_str());
				const std::string sdrFail = visGate.SdrBoundFailure("E4 TR");
				Assert::IsTrue(sdrFail.empty(), Wide(sdrFail).c_str());
			}
		}
	};
}
