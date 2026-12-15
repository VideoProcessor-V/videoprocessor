#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/picture/shared/PictureRect.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/SubtitleTextTestPattern.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;
		constexpr int kTile = 256;

		// A synthetic scene: a sum of separable cosines, amplitude falling as
		// 1/f (natural pictures), frequencies up to the master's Nyquist, an
		// optional defocus (Gaussian, sigma in master pixels).
		struct Scene
		{
			struct Wave { double fx, fy, px, py, amplitude; };
			std::vector<Wave> waves;
			Scene(unsigned seed, double defocusSigma = 0.0, int count = 260)
			{
				std::mt19937 rng(seed);
				std::uniform_real_distribution<double> u(0.0, 1.0);
				for (int i = 0; i < count; ++i)
				{
					const double f = 0.004 * std::pow(0.49 / 0.004, u(rng));   // log-uniform up to Nyquist
					const double angle = u(rng) * kPi;
					Wave w{ f * std::cos(angle), f * std::sin(angle), u(rng) * 2 * kPi, u(rng) * 2 * kPi, 0.0 };
					w.amplitude = 0.012 / std::sqrt(f) * std::exp(-2.0 * kPi * kPi * defocusSigma * defocusSigma * f * f);
					waves.push_back(w);
				}
			}
			// The scene sampled on a w x h grid of master pixels starting at (x0, y0).
			std::vector<double> Sample(int x0, int y0, int w, int h) const
			{
				std::vector<double> out(static_cast<size_t>(w) * h, 0.45);
				std::vector<double> cx(w), cy(h);
				for (const Wave& v : waves)
				{
					// cos(a + b) split into separable terms.
					std::vector<double> sx(w), sy(h);
					for (int x = 0; x < w; ++x) { const double a = 2 * kPi * v.fx * (x0 + x) + v.px; cx[x] = std::cos(a); sx[x] = std::sin(a); }
					for (int y = 0; y < h; ++y) { const double b = 2 * kPi * v.fy * (y0 + y) + v.py; cy[y] = std::cos(b); sy[y] = std::sin(b); }
					for (int y = 0; y < h; ++y)
					{
						double* row = &out[static_cast<size_t>(y) * w];
						const double c = v.amplitude * cy[y], s = v.amplitude * sy[y];
						for (int x = 0; x < w; ++x) row[x] += cx[x] * c - sx[x] * s;
					}
				}
				return out;
			}
		};

		using Kernel = std::function<double(double)>;
		double Sinc(double x) { return std::fabs(x) < 1e-9 ? 1.0 : std::sin(kPi * x) / (kPi * x); }
		const Kernel kLanczos3 = [](double x) { return std::fabs(x) < 3.0 ? Sinc(x) * Sinc(x / 3.0) : 0.0; };
		const Kernel kCatmullRom = [](double x) {
			x = std::fabs(x);
			return x < 1 ? 1.5 * x * x * x - 2.5 * x * x + 1 : x < 2 ? -0.5 * x * x * x + 2.5 * x * x - 4 * x + 2 : 0.0; };
		const Kernel kMitchell = [](double x) {
			x = std::fabs(x);
			const double B = 1.0 / 3, C = 1.0 / 3;
			return x < 1 ? ((12 - 9 * B - 6 * C) * x * x * x + (-18 + 12 * B + 6 * C) * x * x + (6 - 2 * B)) / 6
				: x < 2 ? ((-B - 6 * C) * x * x * x + (6 * B + 30 * C) * x * x + (-12 * B - 48 * C) * x + (8 * B + 24 * C)) / 6 : 0.0; };
		const Kernel kBilinear = [](double x) { x = std::fabs(x); return x < 1 ? 1 - x : 0.0; };

		// The scene mastered at `ratio` of the native height and upscaled to a
		// native kTile x kTile tile with `kernel` (separable), or sampled
		// directly at native resolution when ratio is 1.
		std::vector<float> Tile(const Scene& scene, double ratio, const Kernel& kernel, double grain = 0.0, int codeMax = 1023, unsigned seed = 7, double blocks = 0.0,
			const std::function<double(double)>& transfer = nullptr)
		{
			std::vector<double> native(static_cast<size_t>(kTile) * kTile);
			if (ratio >= 1.0)
				native = scene.Sample(1000, 700, kTile, kTile);
			else
			{
				const int margin = 4;
				const int mw = static_cast<int>(std::ceil(kTile * ratio)) + 2 * margin;
				const int mx0 = static_cast<int>(std::floor(1000 * ratio)) - margin, my0 = static_cast<int>(std::floor(700 * ratio)) - margin;
				const std::vector<double> master = scene.Sample(mx0, my0, mw, mw);
				// Master pixel coordinate of native pixel x: (x + 0.5) * ratio - 0.5.
				auto resample = [&](const double* src, int stride, int count, double* dst, int dstStride, int origin, int m0) {
					for (int x = 0; x < kTile; ++x)
					{
						const double u = (origin + x + 0.5) * ratio - 0.5 - m0;   // master index in the sampled region
						const int c = static_cast<int>(std::floor(u));
						double sum = 0, wsum = 0;
						for (int k = c - 3; k <= c + 4; ++k)
						{
							if (k < 0 || k >= count) continue;
							const double w = kernel(u - k);
							sum += w * src[static_cast<size_t>(k) * stride];
							wsum += w;
						}
						dst[static_cast<size_t>(x) * dstStride] = wsum != 0 ? sum / wsum : 0;
					}
				};
				std::vector<double> rows(static_cast<size_t>(mw) * kTile);
				for (int y = 0; y < mw; ++y) resample(&master[static_cast<size_t>(y) * mw], 1, mw, &rows[static_cast<size_t>(y) * kTile], 1, 1000, mx0);
				for (int x = 0; x < kTile; ++x) resample(&rows[x], kTile, mw, &native[x], kTile, 700, my0);
			}
			std::mt19937 rng(seed);
			std::normal_distribution<double> noise(0.0, 1.0);
			std::vector<float> out(native.size());
			for (int y = 0; y < kTile; ++y)
				for (int x = 0; x < kTile; ++x)
				{
					double v = native[static_cast<size_t>(y) * kTile + x];
					if (grain > 0) v += grain * noise(rng);
					if (blocks > 0) v += blocks * std::sin(13.7 * (x / 8) + 7.1 * (y / 8));   // a per-8x8-block offset
					v = (std::min)(1.0, (std::max)(0.0, v));
					if (transfer) v = transfer(v);
					v = std::round(v * codeMax) / codeMax;
					out[static_cast<size_t>(y) * kTile + x] = static_cast<float>(v);
				}
			return out;
		}

		// Apple TV with Match Dynamic Range off while Dolby Vision is active
		// (owner 2026-10-15): SDR re-encoded into PQ. SDR signal -> light
		// (gamma 2.4) -> SDR white at 203 nits -> PQ signal.
		double SdrToPq(double v)
		{
			const double light = std::pow(v, 2.4) * 203.0 / 10000.0;
			const double m1 = 2610.0 / 16384, m2 = 2523.0 / 4096 * 128, c1 = 3424.0 / 4096, c2 = 2413.0 / 4096 * 32, c3 = 2392.0 / 4096 * 32;
			const double p = std::pow(light, m1);
			return std::pow((c1 + c2 * p) / (1 + c3 * p), m2);
		}

		// A frame of `count` tiles, each from its own scene (seed + i).
		SourceResolution::FrameReading ReadTiles(const std::vector<std::vector<float>>& tiles, int codeMax = 1023, bool textGuard = true,
			bool periodicGuard = true)
		{
			std::vector<SourceResolution::Spectrum> spectra(tiles.size());
			for (size_t i = 0; i < tiles.size(); ++i)
			{
				Assert::IsTrue(SourceResolution::Analyse(tiles[i].data(), kTile, kTile, spectra[i], codeMax));
				spectra[i].coding = VpUnit::CodingEvidence::MeasureTile(tiles[i].data(), kTile, kTile, codeMax);
			}
			SourceResolution::Thresholds t;
			t.codeMaximum = codeMax;
			if (!textGuard) t.textBand = 0.0;
			if (!periodicGuard) t.periodicPeak = 0.0;
			return SourceResolution::ReadFrame(spectra, t);
		}

		template <typename MakeTile>
		SourceResolution::FrameReading ReadScene(MakeTile make, int count = 4, int codeMax = 1023)
		{
			std::vector<std::vector<float>> tiles;
			for (int i = 0; i < count; ++i) tiles.push_back(make(static_cast<unsigned>(i + 1)));
			return ReadTiles(tiles, codeMax);
		}

		void Log(const char* name, const SourceResolution::FrameReading& r)
		{
			char line[256];
			snprintf(line, sizeof(line), "%-34s tiles %d/%d (text %d, periodic %d)  ratio %.4f | v %.3f @%.4f (2nd %.3f, grid %.3f)  h %.3f @%.4f (2nd %.3f, grid %.3f)\n",
				name, r.informativeTiles, r.tiles, r.textTiles, r.periodicTiles, r.ratio, r.vertical.coherence, r.vertical.ratio, r.vertical.runnerUp, r.vertical.grid,
				r.horizontal.coherence, r.horizontal.ratio, r.horizontal.runnerUp, r.horizontal.grid);
			Logger::WriteMessage(line);
		}

		// ---- Real footage (VP_TEST_REAL_FOOTAGE=<folder of the 4K clips>) ----
		std::string EnvValue(const char* name)
		{
			char* v = nullptr;
			size_t n = 0;
			std::string value;
			if (_dupenv_s(&v, &n, name) == 0 && v) value = v;
			std::free(v);
			return value;
		}

		struct Region
		{
			int x0 = 0, y0 = 0, w = 0, h = 0;
			std::vector<double> v;
			double at(int x, int y) const
			{
				x = (std::min)((std::max)(x - x0, 0), w - 1);
				y = (std::min)((std::max)(y - y0, 0), h - 1);
				return v[static_cast<size_t>(y) * w + x];
			}
		};

		std::vector<std::pair<int, double>> Taps(double u, double stretch, int reach, const Kernel& kernel, double& wsum)
		{
			std::vector<std::pair<int, double>> taps;
			wsum = 0;
			const int c = static_cast<int>(std::floor(u));
			for (int k = c - reach; k <= c + reach + 1; ++k)
			{
				const double w = kernel((u - k) / stretch);
				if (w != 0) { taps.push_back({ k, w }); wsum += w; }
			}
			return taps;
		}

		// Separable resample of `in` (global pixel grid) by `scale` (out / in
		// size) into the out-grid region (ox0, oy0, ow, oh). Out pixel X samples
		// in-coordinate (X + 0.5) / scale - 0.5; downscales widen the kernel.
		Region Resample(const Region& in, double scale, int ox0, int oy0, int ow, int oh, const Kernel& kernel, double radius)
		{
			const double stretch = scale < 1.0 ? 1.0 / scale : 1.0;
			const int reach = static_cast<int>(std::ceil(radius * stretch)) + 1;
			Region rows;
			rows.x0 = ox0; rows.y0 = in.y0; rows.w = ow; rows.h = in.h;
			rows.v.assign(static_cast<size_t>(ow) * in.h, 0.0);
			for (int x = 0; x < ow; ++x)
			{
				double wsum = 0;
				const auto taps = Taps((ox0 + x + 0.5) / scale - 0.5, stretch, reach, kernel, wsum);
				for (int y = 0; y < in.h; ++y)
				{
					double sum = 0;
					for (const auto& t : taps) sum += t.second * in.at(t.first, in.y0 + y);
					rows.v[static_cast<size_t>(y) * ow + x] = sum / wsum;
				}
			}
			Region out;
			out.x0 = ox0; out.y0 = oy0; out.w = ow; out.h = oh;
			out.v.assign(static_cast<size_t>(ow) * oh, 0.0);
			for (int y = 0; y < oh; ++y)
			{
				double wsum = 0;
				const auto taps = Taps((oy0 + y + 0.5) / scale - 0.5, stretch, reach, kernel, wsum);
				for (int x = 0; x < ow; ++x)
				{
					double sum = 0;
					for (const auto& t : taps) sum += t.second * rows.at(ox0 + x, t.first);
					out.v[static_cast<size_t>(y) * ow + x] = sum / wsum;
				}
			}
			return out;
		}

		// A coarse coding model: 8x8 DCT, coefficients quantised with a step
		// growing with frequency (`q` codes at DC .. 4q at the corner), inverse.
		void Code8x8(std::vector<float>& tile, int n, double q, int codeMax)
		{
			if (q <= 0) return;
			double basis[8][8];
			for (int k = 0; k < 8; ++k)
				for (int i = 0; i < 8; ++i)
					basis[k][i] = (k == 0 ? std::sqrt(1.0 / 8) : std::sqrt(2.0 / 8)) * std::cos(kPi * (i + 0.5) * k / 8);
			for (int by = 0; by + 8 <= n; by += 8)
				for (int bx = 0; bx + 8 <= n; bx += 8)
				{
					double block[8][8], coef[8][8];
					for (int y = 0; y < 8; ++y)
						for (int x = 0; x < 8; ++x) block[y][x] = tile[static_cast<size_t>(by + y) * n + bx + x] * codeMax;
					for (int v = 0; v < 8; ++v)
						for (int u = 0; u < 8; ++u)
						{
							double sum = 0;
							for (int y = 0; y < 8; ++y)
								for (int x = 0; x < 8; ++x) sum += basis[v][y] * basis[u][x] * block[y][x];
							const double step = q * (1.0 + 3.0 * (u + v) / 14.0);
							coef[v][u] = std::round(sum / step) * step;
						}
					for (int y = 0; y < 8; ++y)
						for (int x = 0; x < 8; ++x)
						{
							double sum = 0;
							for (int v = 0; v < 8; ++v)
								for (int u = 0; u < 8; ++u) sum += basis[v][y] * basis[u][x] * coef[v][u];
							sum = (std::min)(static_cast<double>(codeMax), (std::max)(0.0, sum));
							tile[static_cast<size_t>(by + y) * n + bx + x] = static_cast<float>(std::round(sum) / codeMax);
						}
				}
		}

		// A streaming coder's coarse model (owner 2026-10-16, variable bitrate): square
		// transforms of `block` px (8 / 16 / 32, as HEVC and AV1 choose per area),
		// coefficients quantised with a step growing with frequency (`q` codes at DC ..
		// 4q at the corner), inverse, then an in-loop deblocking filter across the
		// block edges (smooths steps up to 2q codes, as the codecs' filters do).
		void CodeBlocks(std::vector<float>& tile, int n, double q, int codeMax, int block, bool deblock)
		{
			if (q <= 0) return;
			const int B = block;
			std::vector<double> basis(static_cast<size_t>(B) * B);
			for (int k = 0; k < B; ++k)
				for (int i = 0; i < B; ++i)
					basis[static_cast<size_t>(k) * B + i] = (k == 0 ? std::sqrt(1.0 / B) : std::sqrt(2.0 / B)) * std::cos(kPi * (i + 0.5) * k / B);
			std::vector<double> a(static_cast<size_t>(B) * B), b(a.size());
			for (int by = 0; by + B <= n; by += B)
				for (int bx = 0; bx + B <= n; bx += B)
				{
					for (int y = 0; y < B; ++y)
						for (int x = 0; x < B; ++x) a[static_cast<size_t>(y) * B + x] = tile[static_cast<size_t>(by + y) * n + bx + x] * codeMax;
					// Forward, separable: rows then columns.
					for (int y = 0; y < B; ++y)
						for (int u = 0; u < B; ++u)
						{
							double sum = 0;
							for (int x = 0; x < B; ++x) sum += basis[static_cast<size_t>(u) * B + x] * a[static_cast<size_t>(y) * B + x];
							b[static_cast<size_t>(y) * B + u] = sum;
						}
					for (int u = 0; u < B; ++u)
						for (int v = 0; v < B; ++v)
						{
							double sum = 0;
							for (int y = 0; y < B; ++y) sum += basis[static_cast<size_t>(v) * B + y] * b[static_cast<size_t>(y) * B + u];
							const double step = q * (1.0 + 3.0 * (u + v) / (2.0 * (B - 1)));
							a[static_cast<size_t>(v) * B + u] = std::round(sum / step) * step;
						}
					// Inverse.
					for (int u = 0; u < B; ++u)
						for (int y = 0; y < B; ++y)
						{
							double sum = 0;
							for (int v = 0; v < B; ++v) sum += basis[static_cast<size_t>(v) * B + y] * a[static_cast<size_t>(v) * B + u];
							b[static_cast<size_t>(y) * B + u] = sum;
						}
					for (int y = 0; y < B; ++y)
						for (int x = 0; x < B; ++x)
						{
							double sum = 0;
							for (int u = 0; u < B; ++u) sum += basis[static_cast<size_t>(u) * B + x] * b[static_cast<size_t>(y) * B + u];
							tile[static_cast<size_t>(by + y) * n + bx + x] = static_cast<float>((std::min)(static_cast<double>(codeMax), (std::max)(0.0, sum)));
						}
				}
			if (deblock)
			{
				const double limit = 2.0 * q;
				auto filter = [&](float& p1, float& p0, float& q0, float& q1) {
					if (std::fabs(p0 - q0) > limit) return;   // a real edge
					const float np0 = (p1 + 2 * p0 + q0) / 4, nq0 = (p0 + 2 * q0 + q1) / 4;
					p0 = np0; q0 = nq0;
				};
				for (int y = 0; y < n; ++y)
					for (int x = B; x < n; x += B)
					{
						float* r = &tile[static_cast<size_t>(y) * n];
						filter(r[x - 2], r[x - 1], r[x], r[x + 1]);
					}
				for (int y = B; y < n; y += B)
					for (int x = 0; x < n; ++x)
						filter(tile[static_cast<size_t>(y - 2) * n + x], tile[static_cast<size_t>(y - 1) * n + x],
							tile[static_cast<size_t>(y) * n + x], tile[static_cast<size_t>(y + 1) * n + x]);
			}
			for (float& v : tile) v = static_cast<float>(std::round(v) / codeMax);
		}

		SourceResolution::FrameReading Frame(double ratio, double mean, int informative = 4)
		{
			SourceResolution::FrameReading f;
			f.tiles = 4;
			f.informativeTiles = informative;
			f.ratio = ratio;
			f.mean = mean;
			f.signature = mean * 10.0;
			return f;
		}
	}

	TEST_CLASS(SourceResolutionDetectorTests)
	{
	public:
		// False positives first (owner 2026-10-15): real 4K - sharp, grainy,
		// soft, 8-bit - must read native, and flat or dark frames carry no evidence.
		TEST_METHOD(RealFourKReadsNative)
		{
			struct Case { const char* name; double defocus; double grain; int codeMax; };
			const Case cases[] = {
				{ "4K sharp", 0.0, 0.0, 1023 },
				{ "4K light grain", 0.0, 1.5 / 255.0, 1023 },
				{ "4K heavy grain", 0.0, 5.0 / 255.0, 1023 },
				{ "4K 8-bit", 0.0, 0.0, 255 },
				{ "4K soft (sigma 1)", 1.0, 0.0, 1023 },
				{ "4K defocused (sigma 3) + grain", 3.0, 0.5 / 255.0, 1023 },
			};
			for (const Case& c : cases)
			{
				const SourceResolution::FrameReading r = ReadScene([&](unsigned seed) {
					return Tile(Scene(seed, c.defocus), 1.0, kLanczos3, c.grain, c.codeMax, seed); }, 4, c.codeMax);
				Log(c.name, r);
				Assert::IsTrue(r.informative(), L"textured tiles are informative");
				Assert::AreEqual(1.0, r.ratio, (std::wstring(L"native: ") + std::wstring(c.name, c.name + strlen(c.name))).c_str());
			}
		}

		TEST_METHOD(FlatAndDarkTilesCarryNoEvidence)
		{
			std::vector<float> flat(static_cast<size_t>(kTile) * kTile, 0.5f);
			std::vector<float> black(flat.size());
			std::mt19937 rng(3);
			std::uniform_int_distribution<int> lsb(0, 1);
			for (float& v : black) v = (64 + lsb(rng)) / 1023.0f;   // black with 1-code dither
			const SourceResolution::FrameReading r = ReadTiles({ flat, black });
			Assert::AreEqual(0, r.informativeTiles);
			Assert::AreEqual(1.0, r.ratio);
		}

		TEST_METHOD(UpscaledSourcesReadTheirHeight)
		{
			// General: any ratio, any of several upscalers, to a fraction of a percent.
			struct K { const char* name; const Kernel* kernel; };
			const K kernels[] = { { "lanczos3", &kLanczos3 }, { "catmull-rom", &kCatmullRom }, { "mitchell", &kMitchell }, { "bilinear", &kBilinear } };
			for (double ratio : { 1440.0 / 2160, 1080.0 / 2160, 900.0 / 2160, 720.0 / 2160 })
				for (const K& k : kernels)
				{
					const SourceResolution::FrameReading r = ReadScene([&](unsigned seed) { return Tile(Scene(seed), ratio, *k.kernel, 0.0, 1023, seed); });
					char name[96];
					snprintf(name, sizeof(name), "up %.4f %s", ratio, k.name);
					Log(name, r);
					Assert::AreEqual(ratio, r.ratio, 0.01, L"reads the source height");
				}
		}

		TEST_METHOD(OneAxisResampledStaysNative)
		{
			// Real detail on either axis keeps native (a source scaled in one
			// direction only - the 120 fps 4K clips here are vertically scaled).
			std::vector<std::vector<float>> tiles;
			for (unsigned seed = 1; seed <= 4; ++seed)
			{
				const std::vector<float> up = Tile(Scene(seed), 0.5, kLanczos3, 0.0, 1023, seed);
				const std::vector<float> native = Tile(Scene(seed), 1.0, kLanczos3, 0.0, 1023, seed);
				// Rows from the upscale's vertical structure, columns native: take
				// the upscale and add back the native's horizontal-only detail is not
				// separable here, so use the transpose trick: vertical upscale = upscale
				// of the transposed horizontal-native picture.
				std::vector<float> mixed(up.size());
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
						mixed[static_cast<size_t>(y) * kTile + x] = 0.5f * (up[static_cast<size_t>(y) * kTile + x] + native[static_cast<size_t>(x) * kTile + y]);
				tiles.push_back(mixed);
			}
			const SourceResolution::FrameReading r = ReadTiles(tiles);
			Log("mixed: half native detail", r);
			Assert::AreEqual(1.0, r.ratio, L"native detail present: native");
		}

		TEST_METHOD(OneAxisUpscaleReadsThatAxisOnly)
		{
			// Owner 2026-10-16 (common in streaming: anamorphic and deinterlaced sources):
			// a picture resampled down the columns only reads its height on that axis and
			// native across; the both-axes reading stays native (bias to native).
			std::vector<std::vector<float>> tiles;
			for (unsigned seed = 1; seed <= 4; ++seed)
			{
				const Scene scene(seed);
				const int margin = 6, mh = kTile / 2 + 2 * margin;
				// Rows from a half-height master, columns at the native rate.
				const std::vector<double> master = scene.Sample(1000, 350 - margin, kTile, mh);
				std::vector<float> t(static_cast<size_t>(kTile) * kTile);
				for (int y = 0; y < kTile; ++y)
				{
					const double u = (y + 0.5) * 0.5 - 0.5 + margin;
					const int c = static_cast<int>(std::floor(u));
					for (int x = 0; x < kTile; ++x)
					{
						double sum = 0, wsum = 0;
						for (int k = c - 3; k <= c + 4; ++k)
						{
							if (k < 0 || k >= mh) continue;
							const double w = kLanczos3(u - k);
							sum += w * master[static_cast<size_t>(k) * kTile + x];
							wsum += w;
						}
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, sum / wsum)) * 1023.0) / 1023.0);
					}
				}
				tiles.push_back(std::move(t));
			}
			const SourceResolution::FrameReading r = ReadTiles(tiles);
			Log("vertical-only upscale", r);
			char line[120];
			snprintf(line, sizeof(line), "per axis: height %.4f, width %.4f\n", r.ratioV, r.ratioH);
			Logger::WriteMessage(line);
			Assert::AreEqual(1.0, r.ratio, L"both axes: native (detail across)");
			Assert::AreEqual(0.5, r.ratioV, 0.01, L"the height reads its rate");
			Assert::AreEqual(1.0, r.ratioH, L"the width reads native");
			const SourceResolution::FrameReading v = SourceResolution::AxisFrame(r, true);
			Assert::AreEqual(0.5, v.ratio, 0.01, L"the vertical axis frame");
			// A native picture reads native on both axes.
			const SourceResolution::FrameReading n = ReadScene([&](unsigned seed) { return Tile(Scene(seed), 1.0, kLanczos3, 0.0, 1023, seed); });
			Assert::IsTrue(n.ratioV == 1.0 && n.ratioH == 1.0, L"native: native on each axis");
		}

		TEST_METHOD(UpscaledWithCodingAndGrain)
		{
			const double ratio = 0.5;
			const SourceResolution::FrameReading eight = ReadScene([&](unsigned seed) { return Tile(Scene(seed), ratio, kLanczos3, 0.0, 255, seed); }, 4, 255);
			Log("up 0.5 lanczos 8-bit", eight);
			Assert::AreEqual(ratio, eight.ratio, 0.01, L"8-bit upscale");
			// Coded or re-grained after the upscale: the height or native, never a wrong lower height.
			for (double q : { 1.0, 2.0, 4.0 })
			{
				const SourceResolution::FrameReading coded = ReadScene([&](unsigned seed) {
					std::vector<float> t = Tile(Scene(seed), ratio, kCatmullRom, 0.0, 1023, seed);
					Code8x8(t, kTile, q, 1023);
					return t; });
				char name[64];
				snprintf(name, sizeof(name), "up 0.5 catmull coded q%.0f", q);
				Log(name, coded);
				Assert::IsTrue(coded.ratio == 1.0 || std::fabs(coded.ratio - ratio) <= 0.01, L"coded: height or native");
			}
			for (double grain : { 0.5, 1.5, 4.0 })
			{
				const SourceResolution::FrameReading g = ReadScene([&](unsigned seed) { return Tile(Scene(seed), ratio, kLanczos3, grain / 255.0, 1023, seed); });
				char name[64];
				snprintf(name, sizeof(name), "up 0.5 lanczos + grain %.1f", grain);
				Log(name, g);
				Assert::IsTrue(g.ratio == 1.0 || std::fabs(g.ratio - ratio) <= 0.01, L"re-grained: height or native");
			}
		}

		TEST_METHOD(SdrRemappedToPqKeepsItsReading)
		{
			// Apple TV, Match Dynamic Range off while Dolby Vision is active
			// (owner 2026-10-15): SDR re-encoded into PQ. A per-value curve does
			// not move the resample rate: real 4K stays native, an upscaled 1080
			// still reads 1080, in PQ codes.
			const SourceResolution::FrameReading native = ReadScene([&](unsigned seed) { return Tile(Scene(seed), 1.0, kLanczos3, 0.0, 1023, seed, 0.0, SdrToPq); });
			Log("4K SDR in PQ", native);
			Assert::IsTrue(native.informative(), L"SDR texture in PQ codes is still informative");
			Assert::AreEqual(1.0, native.ratio, L"real 4K in PQ reads native");
			const SourceResolution::FrameReading up = ReadScene([&](unsigned seed) { return Tile(Scene(seed), 0.5, kCatmullRom, 0.0, 1023, seed, 0.0, SdrToPq); });
			Log("up 0.5 SDR in PQ", up);
			Assert::AreEqual(0.5, up.ratio, 0.01, L"upscaled 1080 in PQ reads 1080");
		}

		// Spec 1b / 2d (owner 2026-10-15: the debander serves any low-bitrate
		// source, native 4K included): bitrate quality and effective bit depth.
		TEST_METHOD(BlockedFrameReadsLowQualityAndCleanStaysHigh)
		{
			// The spec's blocked frame: a smooth gradient (a sky) coded hard, so
			// the blocks lose their inner detail and step at their edges.
			auto smooth = [](unsigned seed) {
				std::vector<float> t(static_cast<size_t>(kTile) * kTile);
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round((0.3 + 0.25 * (x + 0.6 * y) / kTile + 0.02 * std::sin(0.02 * x * seed)) * 1023.0) / 1023.0);
				return t; };
			const SourceResolution::FrameReading clean = ReadScene([&](unsigned seed) {
				return Tile(Scene(seed), 1.0, kLanczos3, 1.0 / 255.0, 1023, seed); });
			const SourceResolution::FrameReading blocked = ReadScene([&](unsigned seed) {
				std::vector<float> t = smooth(seed);
				Code8x8(t, kTile, 24.0, 1023);
				return t; });
			char line[200];
			snprintf(line, sizeof(line), "clean: quality %.2f blockiness %.2f band %.3f bits %.1f | blocked: quality %.2f blockiness %.2f band %.3f\n",
				clean.bitrateQuality, clean.coding.blockiness, clean.bandShare, clean.effectiveBits, blocked.bitrateQuality, blocked.coding.blockiness, blocked.bandShare);
			Logger::WriteMessage(line);
			Assert::IsTrue(clean.bitrateQuality > 0.8, L"a clean frame reads clean");
			Assert::IsTrue(blocked.bitrateQuality < 0.5, L"a blocked frame reads below 0.5 (spec 4)");
		}

		TEST_METHOD(EffectiveBitDepthReadsEightBitContentInATenBitSignal)
		{
			// Ramps (diagonal, a few hundred codes across a tile) plus gentle texture.
			auto ramp = [](unsigned seed, int bits, bool pq, double grain) {
				std::mt19937 rng(seed);
				std::normal_distribution<double> noise(0.0, 1.0);
				const double levels = std::pow(2.0, bits) - 1.0;
				std::vector<float> t(static_cast<size_t>(kTile) * kTile);
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
					{
						double v = 0.15 + 0.6 * (x + y) / (2.0 * kTile) + 0.01 * std::sin(0.05 * x * (seed + 1));
						if (grain > 0) v += grain * noise(rng);
						v = std::round((std::min)(1.0, (std::max)(0.0, v)) * levels) / levels;   // the content's own depth
						if (pq) v = SdrToPq(v);
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round(v * 1023.0) / 1023.0);   // the 10-bit signal
					}
				return t;
			};
			const SourceResolution::FrameReading eight = ReadScene([&](unsigned seed) { return ramp(seed, 8, false, 0.0); });
			const SourceResolution::FrameReading ten = ReadScene([&](unsigned seed) { return ramp(seed, 10, false, 0.0); });
			const SourceResolution::FrameReading eightPq = ReadScene([&](unsigned seed) { return ramp(seed, 8, true, 0.0); });
			const SourceResolution::FrameReading tenGrain = ReadScene([&](unsigned seed) { return ramp(seed, 10, false, 2.0 / 1023.0); });
			char line[200];
			snprintf(line, sizeof(line), "bits: 8-in-10 %.2f, 10 %.2f, 8 via SDR->PQ %.2f, 10 + grain %.2f; banding 8-in-10 %.3f, 10 %.3f\n",
				eight.effectiveBits, ten.effectiveBits, eightPq.effectiveBits, tenGrain.effectiveBits, eight.bandShare, ten.bandShare);
			Logger::WriteMessage(line);
			Assert::AreEqual(8.0, eight.effectiveBits, 0.3, L"8-bit content in a 10-bit signal reads 8");
			Assert::AreEqual(10.0, ten.effectiveBits, 0.3, L"true 10-bit reads 10");
			// 8-bit SDR re-encoded to PQ spans about half the PQ code range (SDR
			// white at 203 nits is PQ code ~590), two codes per level: the step
			// the debander must hide is a 9-bit step in PQ codes - read as such,
			// not as true 10-bit.
			Assert::AreEqual(9.0, eightPq.effectiveBits, 0.35, L"8-bit content re-encoded to PQ (Apple TV LLDV) reads its step in PQ codes");
			Assert::AreEqual(10.0, tenGrain.effectiveBits, 0.3, L"grain does not change a true 10-bit reading");
		}

		TEST_METHOD(ShallowEightBitSkyReadsAsBanded)
		{
			// A sky: a shallow gradient (a few 8-bit levels across a tile) shows
			// band edges; the same sky in 10-bit with a little grain does not.
			auto sky = [](unsigned seed, double levels, double grain) {
				std::mt19937 rng(seed);
				std::normal_distribution<double> noise(0.0, 1.0);
				std::vector<float> t(static_cast<size_t>(kTile) * kTile);
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
					{
						double v = 0.55 + (12.0 / 255.0) * (0.7 * x + 0.3 * y) / kTile + 0.002 * seed;
						if (grain > 0) v += grain * noise(rng);
						v = std::round(v * levels) / levels;
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round(v * 1023.0) / 1023.0);
					}
				return t;
			};
			const SourceResolution::FrameReading banded = ReadScene([&](unsigned seed) { return sky(seed, 255.0, 0.0); });
			const SourceResolution::FrameReading smooth = ReadScene([&](unsigned seed) { return sky(seed, 1023.0, 1.5 / 1023.0); });
			char line[160];
			snprintf(line, sizeof(line), "sky: 8-bit band share %.3f quality %.2f | 10-bit + grain band share %.3f quality %.2f\n",
				banded.bandShare, banded.bitrateQuality, smooth.bandShare, smooth.bitrateQuality);
			Logger::WriteMessage(line);
			Assert::IsTrue(banded.bandShare > 0.05 && banded.bitrateQuality < 0.8, L"the 8-bit sky reads banded");
			Assert::IsTrue(smooth.bandShare < 0.02 && smooth.bitrateQuality > 0.9, L"the 10-bit grainy sky reads clean");
		}

		// Real 4K footage (VP_TEST_REAL_FOOTAGE; skipped when unset): the
		// genuine frames, the same frames coded, and re-mastered at lower
		// heights then upscaled with several kernels (and coded). Gates: every
		// genuine frame reads native; every uncoded upscale reads its ratio
		// within 0.01; coded upscales read their ratio or native. CSV in
		// VP_TEST_CORPUS_DIR when set.
		BEGIN_TEST_METHOD_ATTRIBUTE(RealFootageReadings)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealFootageReadings)
		{
			struct ScopedFile
			{
				FILE* fp = nullptr;
				ScopedFile() = default;
				~ScopedFile() { Close(); }
				void Close() { if (fp) { fclose(fp); fp = nullptr; } }
				ScopedFile(const ScopedFile&) = delete;
				ScopedFile& operator=(const ScopedFile&) = delete;
			};

			const std::string folder = EnvValue("VP_TEST_REAL_FOOTAGE");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, "SourceResolutionDetectorTests::RealFootageReadings",
				!folder.empty(), "VP_TEST_REAL_FOOTAGE not set"))
				return;
			struct Clip { std::string file; bool y4m; long long frames; };
			const Clip clips[] = {
				{ "Bosphorus_3840x2160_120fps_420_10bit_YUV.yuv", false, 600 }, { "Jockey_3840x2160_120fps_420_10bit_YUV.yuv", false, 600 },
				{ "ReadySetGo_3840x2160_120fps_420_10bit_YUV.yuv", false, 600 }, { "YachtRide_3840x2160_120fps_420_10bit_YUV.yuv", false, 600 },
				{ "ShakeNDry_3840x2160_120fps_420_10bit_YUV.yuv", false, 300 }, { "park_joy_2160p50.y4m", true, 500 }, { "crowd_run_2160p50.y4m", true, 500 } };
			constexpr int kClipCount = static_cast<int>(sizeof(clips) / sizeof(clips[0]));
			const int W = 3840, H = 2160;
			struct K { const char* name; const Kernel* kernel; double radius; };
			const K kernels[] = { { "lanczos3", &kLanczos3, 3 }, { "catmull", &kCatmullRom, 2 }, { "mitchell", &kMitchell, 2 }, { "bilinear", &kBilinear, 1 } };
			const std::string corpus = EnvValue("VP_TEST_CORPUS_DIR");
			ScopedFile csv;
			if (!corpus.empty())
				Assert::IsTrue(fopen_s(&csv.fp, (corpus + "\\source-resolution.csv").c_str(), "w") == 0 && csv.fp != nullptr,
					L"RealFootageReadings: failed to open VP_TEST_CORPUS_DIR\\source-resolution.csv");
			if (csv.fp) fprintf(csv.fp, "clip,frame,case,truth,informative,ratio,v_coherence,v_ratio,v_runnerup,v_grid,h_coherence,h_ratio,h_runnerup,h_grid,ms_per_tile\n");
			int clipsRead = 0, framesAnalysed = 0, failures = 0;
			std::string failureText;
			double nativeDetailLowest = 1e9, upscaleDetailHighest = -1e9, detailGap = 1e9;
			double peakNative = 0.0, peakUpscale = 0.0;
			for (const Clip& clip : clips)
			{
				const std::string clipPath = folder + "\\" + clip.file;
				ScopedFile f;
				Assert::IsTrue(fopen_s(&f.fp, clipPath.c_str(), "rb") == 0 && f.fp != nullptr,
					(L"RealFootageReadings: failed to open required clip " + std::wstring(clipPath.begin(), clipPath.end())).c_str());
				long long header = 0;
				if (clip.y4m)
				{
					int c = EOF;
					while ((c = fgetc(f.fp)) != EOF && c != '\n') ++header;
					Assert::AreEqual(static_cast<int>('\n'), c, L"RealFootageReadings: truncated Y4M header");
					++header;
				}
				const int codeMax = clip.y4m ? 255 : 1023;
				for (long long frameIndex : { clip.frames / 5, clip.frames * 3 / 5 })
				{
					Region frame;
					frame.w = W; frame.h = H;
					frame.v.resize(static_cast<size_t>(W) * H);
					if (clip.y4m)
					{
						Assert::AreEqual(0, _fseeki64(f.fp, header + frameIndex * (static_cast<long long>(W) * H * 3 / 2 + 6) + 6, SEEK_SET),
							L"RealFootageReadings: _fseeki64 failed on Y4M clip");
						std::vector<uint8_t> y(static_cast<size_t>(W) * H);
						Assert::AreEqual(y.size(), fread(y.data(), 1, y.size(), f.fp), L"RealFootageReadings: truncated Y4M frame read");
						for (size_t i = 0; i < y.size(); ++i) frame.v[i] = y[i];
					}
					else
					{
						Assert::AreEqual(0, _fseeki64(f.fp, frameIndex * static_cast<long long>(W) * H * 3, SEEK_SET),
							L"RealFootageReadings: _fseeki64 failed on YUV clip");
						std::vector<uint16_t> y(static_cast<size_t>(W) * H);
						Assert::AreEqual(y.size(), fread(y.data(), 2, y.size(), f.fp), L"RealFootageReadings: truncated YUV frame read");
						for (size_t i = 0; i < y.size(); ++i) frame.v[i] = y[i];
					}
					++framesAnalysed;
					for (double& v : frame.v) v /= codeMax;
					struct Case { std::string name; double ratio; const K* kernel; double q; };
					std::vector<Case> cases = { { "native", 1.0, nullptr, 0.0 }, { "native coded q2", 1.0, nullptr, 2.0 }, { "native coded q6", 1.0, nullptr, 6.0 } };
					for (double ratio : { 1440.0 / 2160, 1080.0 / 2160, 900.0 / 2160, 720.0 / 2160 })
						for (const K& k : kernels)
						{
							char name[64];
							snprintf(name, sizeof(name), "up %.3f %s", ratio, k.name);
							cases.push_back({ name, ratio, &k, 0.0 });
							if (&k == &kernels[0] || &k == &kernels[1]) cases.push_back({ std::string(name) + " q4", ratio, &k, 4.0 });
						}
					double frameNative = 1e9, frameUpscale = -1e9;
					for (const Case& c : cases)
					{
						std::vector<SourceResolution::Spectrum> spectra;
						double analyseMs = 0.0;
						for (int ty = 0; ty < 3; ++ty)
							for (int tx = 0; tx < 4; ++tx)
							{
								const int X0 = 320 + tx * 860, Y0 = 300 + ty * 620;
								std::vector<float> tile(static_cast<size_t>(kTile) * kTile);
								if (c.ratio >= 1.0)
								{
									for (int y = 0; y < kTile; ++y)
										for (int x = 0; x < kTile; ++x)
											tile[static_cast<size_t>(y) * kTile + x] = static_cast<float>(frame.v[static_cast<size_t>(Y0 + y) * W + X0 + x]);
								}
								else
								{
									// The master (lanczos3 downscale of the native frame), coded values, then the upscale back.
									const int m0x = static_cast<int>(std::floor(X0 * c.ratio)) - 8, m0y = static_cast<int>(std::floor(Y0 * c.ratio)) - 8;
									const int mw = static_cast<int>(std::ceil(kTile * c.ratio)) + 16;
									const int reach = static_cast<int>(std::ceil(3.0 / c.ratio)) + 4;
									Region src;
									src.x0 = static_cast<int>(m0x / c.ratio) - reach; src.y0 = static_cast<int>(m0y / c.ratio) - reach;
									src.w = static_cast<int>(mw / c.ratio) + 2 * reach; src.h = src.w;
									src.v.resize(static_cast<size_t>(src.w) * src.h);
									for (int y = 0; y < src.h; ++y)
										for (int x = 0; x < src.w; ++x)
											src.v[static_cast<size_t>(y) * src.w + x] = frame.v[static_cast<size_t>((std::min)(H - 1, (std::max)(0, src.y0 + y))) * W +
												(std::min)(W - 1, (std::max)(0, src.x0 + x))];
									Region master = Resample(src, c.ratio, m0x, m0y, mw, mw, kLanczos3, 3);
									for (double& v : master.v) v = std::round((std::min)(1.0, (std::max)(0.0, v)) * codeMax) / codeMax;
									const Region up = Resample(master, 1.0 / c.ratio, X0, Y0, kTile, kTile, *c.kernel->kernel, c.kernel->radius);
									for (size_t i = 0; i < tile.size(); ++i)
										tile[i] = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, up.v[i])) * codeMax) / codeMax);
								}
								Code8x8(tile, kTile, c.q, codeMax);
								SourceResolution::Spectrum spectrum;
								const auto start = std::chrono::steady_clock::now();
								SourceResolution::Analyse(tile.data(), kTile, kTile, spectrum, codeMax);
								analyseMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
								spectrum.coding = VpUnit::CodingEvidence::MeasureTile(tile.data(), kTile, kTile, codeMax);
								spectra.push_back(std::move(spectrum));
							}
						SourceResolution::Thresholds t;
						t.codeMaximum = codeMax;
						const SourceResolution::FrameReading r = SourceResolution::ReadFrame(spectra, t);
						char name[160];
						snprintf(name, sizeof(name), "%.10s f%lld %s [q %.2f bits %.1f blk %.2f band %.3f]", clip.file.c_str(), frameIndex, c.name.c_str(), r.bitrateQuality, r.effectiveBits, r.coding.blockiness, r.bandShare);
						Log(name, r);
						if (c.ratio >= 1.0) peakNative = (std::max)(peakNative, r.peakiness);
						else peakUpscale = (std::max)(peakUpscale, r.peakiness);
						{
							// Variable bitrate (owner 2026-10-16): detail above the rate in question.
							// Per frame: native (clean or light coding) against this frame's 1080 upscales.
							const double d = SourceResolution::DetailAbove(r, 0.5);
							if (!std::isinf(d))
							{
								if (c.ratio >= 1.0 && c.q < 6.0) frameNative = (std::min)(frameNative, d);
								else if (c.ratio == 0.5) frameUpscale = (std::max)(frameUpscale, d);
							}
						}
						if (csv.fp) fprintf(csv.fp, "%s,%lld,%s,%.4f,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.2f\n", clip.file.c_str(), frameIndex, c.name.c_str(), c.ratio,
							r.informativeTiles, r.ratio, r.vertical.coherence, r.vertical.ratio, r.vertical.runnerUp, r.vertical.grid,
							r.horizontal.coherence, r.horizontal.ratio, r.horizontal.runnerUp, r.horizontal.grid, analyseMs / spectra.size());
						if (csv.fp && !r.verticalCurve.empty())
						{
							auto lv = [&](const std::vector<double>& c, int j) { double v = 0; for (int m = j * kTile / 8 - 2; m <= j * kTile / 8 + 2; ++m) if (m >= 0 && m < kTile) v = (std::max)(v, c[m]); return v; };
							fprintf(csv.fp, "#grid,%s,%lld,%s", clip.file.c_str(), frameIndex, c.name.c_str());
							for (int j = 2; j <= 7; ++j) fprintf(csv.fp, ",%.3f/%.3f", lv(r.verticalCurve, j), lv(r.horizontalCurve, j));
							fprintf(csv.fp, "\n");
						}
						const bool pass = c.ratio >= 1.0 ? r.ratio == 1.0
							: c.q > 0.0 ? (r.ratio == 1.0 || std::fabs(r.ratio - c.ratio) <= 0.01)
							: std::fabs(r.ratio - c.ratio) <= 0.01;
						if (!pass)
						{
							++failures;
							if (failureText.size() < 1500) failureText += std::string(name) + "; ";
						}
					}
					if (frameNative < 1e9 && frameUpscale > -1e9)
					{
						detailGap = (std::min)(detailGap, frameNative - frameUpscale);
						nativeDetailLowest = (std::min)(nativeDetailLowest, frameNative);
						upscaleDetailHighest = (std::max)(upscaleDetailHighest, frameUpscale);
					}
				}
				++clipsRead;
			}
			csv.Close();
			char summary[128];
			snprintf(summary, sizeof(summary), "Real footage: %d clips, %d gate failures\n", clipsRead, failures);
			Logger::WriteMessage(summary);
			if (!failureText.empty()) Logger::WriteMessage(("Failed: " + failureText + "\n").c_str());
			char detail[200];
			snprintf(detail, sizeof(detail), "Detail above 1080: native lowest %.2f, its 1080 upscales highest %.2f; smallest gap in a frame %.2f (margin %.2f)\n",
				nativeDetailLowest, upscaleDetailHighest, detailGap, SourceResolution::Tracker::Settings{}.detailMarginDecades);
			Logger::WriteMessage(detail);
			{
				char pk[128];
				snprintf(pk, sizeof(pk), "Peakiness (largest): native %.1f, upscales %.1f\n", peakNative, peakUpscale);
				Logger::WriteMessage(pk);
			}
			// A configured folder that yields no clip proves nothing: the gates below would pass on zero clips.
			Assert::AreEqual(kClipCount, clipsRead, L"VP_TEST_REAL_FOOTAGE is set: every listed 4K clip must open and decode");
			Assert::AreEqual(kClipCount * 2, framesAnalysed, L"RealFootageReadings: every sampled frame across all clips must be analysed");
			Assert::AreEqual(0, failures, L"real-footage gates (see the log)");
			// Every real 4K frame stands above its own 1080 upscales by more than the margin.
			Assert::IsTrue(detailGap < 1e8 && detailGap > SourceResolution::Tracker::Settings{}.detailMarginDecades, L"real 4K holds more detail above than its upscales");
		}

		// Planner G18 (2026-10-16): real codecs. tools/make_codec_corpus.py makes x265 /
		// x264 / AV1-with-film-grain encodes of the real clips - native 4K, a 1080 rendition
		// upscaled by the player, and a 1080 master upscaled then coded at 4K - and decodes
		// P/B frames to raw 10-bit 4:2:0. Gate: no native frame reads lower; an upscale
		// reads its height or native, never a wrong height. The share read is reported.
		BEGIN_TEST_METHOD_ATTRIBUTE(RealCodecReadings)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RealCodecReadings)
		{
			struct ScopedFile
			{
				FILE* fp = nullptr;
				ScopedFile() = default;
				~ScopedFile() { Close(); }
				void Close() { if (fp) { fclose(fp); fp = nullptr; } }
				ScopedFile(const ScopedFile&) = delete;
				ScopedFile& operator=(const ScopedFile&) = delete;
			};

			const std::string folder = EnvValue("VP_TEST_CODEC_CORPUS");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus, "SourceResolutionDetectorTests::RealCodecReadings",
				!folder.empty(), "VP_TEST_CODEC_CORPUS not set"))
				return;
			ScopedFile manifest;
			const bool manifestOpened = fopen_s(&manifest.fp, (folder + "\\manifest.csv").c_str(), "r") == 0 && manifest.fp != nullptr;
			Assert::IsTrue(manifestOpened, L"VP_TEST_CODEC_CORPUS is set but has no readable manifest.csv");
			const int W = 3840, H = 2160, codeMax = 1023;
			struct Tally { int frames = 0, height = 0, native = 0, wrong = 0; };
			std::map<std::string, Tally> tallies;
			std::map<std::string, std::vector<double>> curveSums;
			std::map<std::string, int> curveCounts;
			struct FrameLift { double detail, lift; };
			std::map<std::string, std::vector<FrameLift>> lifts;
			std::map<std::string, std::string> kinds;
			int nativeLower = 0, wrongHeight = 0, cases = 0, totalFramesAnalysed = 0;
			std::string failures;
			char lineBuffer[512];
			Assert::IsNotNull(fgets(lineBuffer, sizeof(lineBuffer), manifest.fp), L"RealCodecReadings: manifest.csv is empty");
			while (fgets(lineBuffer, sizeof(lineBuffer), manifest.fp))
			{
				std::vector<std::string> f;
				std::string field;
				for (const char* c = lineBuffer; *c && *c != '\n' && *c != '\r'; ++c)
				{
					if (*c == ',') { f.push_back(field); field.clear(); }
					else field += *c;
				}
				f.push_back(field);
				if (f.size() == 1 && f[0].empty()) continue;
				Assert::IsTrue(f.size() >= 8, L"RealCodecReadings: malformed manifest.csv row");
				const double truth = atof(f[6].c_str());
				const int frames = atoi(f[7].c_str());
				Assert::IsTrue(frames > 0, L"RealCodecReadings: manifest.csv row must declare positive frame count");
				const std::string casePath = folder + "\\" + f[0];
				ScopedFile in;
				Assert::IsTrue(fopen_s(&in.fp, casePath.c_str(), "rb") == 0 && in.fp != nullptr,
					(L"RealCodecReadings: failed to open manifest stream " + std::wstring(casePath.begin(), casePath.end())).c_str());
				const std::string key = f[2] + " " + f[3] + " crf" + f[4] + (f[5].empty() ? "" : " " + f[5]);
				const int framesBeforeCase = tallies[key].frames;
				std::vector<uint16_t> y(static_cast<size_t>(W) * H);
				for (int frame = 0; frame < frames; ++frame)
				{
					Assert::AreEqual(0, _fseeki64(in.fp, static_cast<long long>(frame) * W * H * 3, SEEK_SET),
						L"RealCodecReadings: _fseeki64 failed on codec stream");
					Assert::AreEqual(y.size(), fread(y.data(), 2, y.size(), in.fp),
						L"RealCodecReadings: truncated Y plane in codec stream");
					++totalFramesAnalysed;
					std::vector<SourceResolution::Spectrum> spectra;
					for (int ty = 0; ty < 3; ++ty)
						for (int tx = 0; tx < 4; ++tx)
						{
							const int X0 = 320 + tx * 860, Y0 = 300 + ty * 620;
							std::vector<float> tile(static_cast<size_t>(kTile) * kTile);
							for (int yy = 0; yy < kTile; ++yy)
								for (int xx = 0; xx < kTile; ++xx)
									tile[static_cast<size_t>(yy) * kTile + xx] = y[static_cast<size_t>(Y0 + yy) * W + X0 + xx] / static_cast<float>(codeMax);
							SourceResolution::Spectrum spectrum;
							SourceResolution::Analyse(tile.data(), kTile, kTile, spectrum, codeMax);
							spectrum.coding = VpUnit::CodingEvidence::MeasureTile(tile.data(), kTile, kTile, codeMax);
							spectra.push_back(std::move(spectrum));
						}
					SourceResolution::Thresholds t;
					t.codeMaximum = codeMax;
					const SourceResolution::FrameReading r = SourceResolution::ReadFrame(spectra, t);
					Tally& tally = tallies[key];
					++tally.frames;
					// Diagnostic (2K master coded at 4K, 2026-10-16): the coherence curves summed
					// over the frames of each case, to see whether a weak peak builds over time.
					if (!r.verticalCurve.empty() && r.verticalCurve.size() == r.horizontalCurve.size())
					{
						std::vector<double>& sum = curveSums[key];
						if (sum.empty()) sum.assign(r.verticalCurve.size(), 0.0);
						for (size_t m = 0; m < sum.size(); ++m) sum[m] += (std::min)(r.verticalCurve[m], r.horizontalCurve[m]);
						++curveCounts[key];
					}
					if (!r.verticalCurve.empty() && r.verticalCurve.size() == r.horizontalCurve.size() && !r.verticalPower.empty())
					{
						const int n = static_cast<int>(r.verticalCurve.size());
						std::vector<double> body;
						for (int m = n / 8; m < n * 95 / 100; ++m) body.push_back((std::min)(r.verticalCurve[m], r.horizontalCurve[m]));
						std::nth_element(body.begin(), body.begin() + body.size() / 2, body.end());
						double at = 0.0;
						for (int m = n / 2 - 2; m <= n / 2 + 2; ++m) at = (std::max)(at, (std::min)(r.verticalCurve[m], r.horizontalCurve[m]));
						double fine = 0.0;
						const size_t bins = r.verticalPower.size();
						for (size_t k = bins / 2; k < bins; ++k) fine += r.verticalPower[k] + r.horizontalPower[k];
						lifts[f[0]].push_back({ std::log10(fine + 1e-30), at - body[body.size() / 2] });
						kinds[f[0]] = f[0].find("master1080") != std::string::npos ? "master1080" : truth >= 1.0 ? "native" : "stream";
					}
					const bool native = r.ratio >= 1.0, height = std::fabs(r.ratio - truth) <= 0.01;
					if (truth >= 1.0)
					{
						if (native) ++tally.native;
						else { ++tally.wrong; ++nativeLower; }
					}
					else if (height) ++tally.height;
					else if (native) ++tally.native;
					else { ++tally.wrong; ++wrongHeight; }
					if (!native && !height && failures.size() < 1500)
					{
						char what[160];
						snprintf(what, sizeof(what), "%s f%d reads %.3f (v %.3f@%.3f h %.3f@%.3f); ", f[0].c_str(), frame, r.ratio,
							r.vertical.coherence, r.vertical.ratio, r.horizontal.coherence, r.horizontal.ratio);
						failures += what;
					}
				}
				Assert::AreEqual(frames, tallies[key].frames - framesBeforeCase,
					L"RealCodecReadings: decoded frame count must match manifest.csv frames");
				++cases;
			}
			manifest.Close();
			{
				// Q3: the sharpest fifth of each case's frames against all of them; the cases
				// separate only if every master1080 case's sharp-frame lift is above every native's.
				double masterLowest = 1e9, nativeHighest = -1e9;
				for (auto& entry : lifts)
				{
					std::vector<FrameLift>& v = entry.second;
					if (v.size() < 2) continue;
					double all = 0.0;
					for (const FrameLift& fl : v) all += fl.lift;
					all /= v.size();
					std::sort(v.begin(), v.end(), [](const FrameLift& a, const FrameLift& b) { return a.detail > b.detail; });
					const size_t top = (std::max)(size_t{ 1 }, v.size() / 4);
					double sharp = 0.0;
					for (size_t i = 0; i < top; ++i) sharp += v[i].lift;
					sharp /= top;
					const std::string& kind = kinds[entry.first];
					if (kind == "master1080") masterLowest = (std::min)(masterLowest, sharp);
					if (kind == "native") nativeHighest = (std::max)(nativeHighest, sharp);
					char row[220];
					snprintf(row, sizeof(row), "Q3 %-10s %-34s lift at 1/2: all frames %.3f, sharpest frame(s) %.3f\n", kind.c_str(), entry.first.c_str(), all, sharp);
					Logger::WriteMessage(row);
				}
				char row[200];
				snprintf(row, sizeof(row), "Q3: master1080 sharpest-fifth lift lowest %.3f; native highest %.3f -> %s\n", masterLowest, nativeHighest,
					masterLowest > nativeHighest ? "SEPARATES" : "does not separate");
				Logger::WriteMessage(row);
			}
			for (const auto& entry : tallies)
			{
				char row[200];
				snprintf(row, sizeof(row), "%-34s frames %3d: height %3d, native %3d, wrong %d\n", entry.first.c_str(), entry.second.frames,
					entry.second.height, entry.second.native, entry.second.wrong);
				Logger::WriteMessage(row);
			}
			for (const auto& entry : curveSums)
			{
				// The summed curve (min of the axes, per frame): the level at 1/2 (the 1080 rate,
				// +-2 bins) against the curve's median over the candidates (the floor).
				const std::vector<double>& c = entry.second;
				const int n = static_cast<int>(c.size());
				const double frames = curveCounts[entry.first];
				std::vector<double> body;
				for (int m = n / 8; m < n * 95 / 100; ++m) body.push_back(c[m] / frames);
				std::nth_element(body.begin(), body.begin() + body.size() / 2, body.end());
				const double floorLevel = body[body.size() / 2];
				double at = 0.0, at38 = 0.0, at58 = 0.0;
				for (int m = n / 2 - 2; m <= n / 2 + 2; ++m) at = (std::max)(at, c[m] / frames);
				for (int m = 3 * n / 8 - 2; m <= 3 * n / 8 + 2; ++m) at38 = (std::max)(at38, c[m] / frames);
				for (int m = 5 * n / 8 - 2; m <= 5 * n / 8 + 2; ++m) at58 = (std::max)(at58, c[m] / frames);
				char row[200];
				snprintf(row, sizeof(row), "curve %-34s at 1/2 %.3f (3/8 %.3f, 5/8 %.3f), floor %.3f, over floor %.3f\n",
					entry.first.c_str(), at, at38, at58, floorLevel, at - floorLevel);
				Logger::WriteMessage(row);
			}
			char summary[160];
			snprintf(summary, sizeof(summary), "Real codecs: %d cases; native frames read lower %d; upscales read a wrong height %d\n", cases, nativeLower, wrongHeight);
			Logger::WriteMessage(summary);
			if (!failures.empty()) Logger::WriteMessage(("Wrong: " + failures + "\n").c_str());
			Assert::IsTrue(cases > 0 && totalFramesAnalysed > 0, L"VP_TEST_CODEC_CORPUS must contain and decode at least one stream");
			Assert::AreEqual(0, nativeLower, L"no native frame reads lower (the invariant)");
			Assert::AreEqual(0, wrongHeight, L"an upscale reads its height or native, never a wrong height");
		}

		// The tracker: lower only with sustained evidence, native at once.
		TEST_METHOD(TrackerNeedsShotsAndTimeBeforeALowerReading)
		{
			SourceResolution::Tracker tracker;
			double t = 0.0;
			// 10 shots of 4 s each (every shot a new mean level), at 4 readings a second.
			int declaredAt = -1;
			for (int shot = 0; shot < 20; ++shot)
				for (int i = 0; i < 16; ++i, t += 0.25)
				{
					tracker.Update(Frame(0.5, 0.2 + 0.1 * (shot % 2) + 0.001 * i), t);
					if (declaredAt < 0 && tracker.Ratio() < 1.0) declaredAt = static_cast<int>(t);
				}
			Assert::AreEqual(0.5, tracker.Ratio(), 1e-9);
			Assert::AreEqual(1080, tracker.Height(2160));
			Assert::IsTrue(declaredAt >= SourceResolution::Tracker::Settings{}.minimumSeconds, L"not before the standard evidence time");
			// One frame of real detail: native at once.
			tracker.Update(Frame(1.0, 0.25), t += 0.25);
			Assert::AreEqual(1.0, tracker.Ratio());
		}

		TEST_METHOD(TrackerKeepsNativeThroughSoftShotsOfARealFilm)
		{
			// source_resolution_latch_fixes off: the behaviour before - any sharp shot within the 120 s
			// window keeps native.
			SourceResolution::Tracker::Settings old;
			old.latchFixes = false;
			SourceResolution::Tracker tracker(old);
			double t = 0.0;
			// Long soft stretches (reading 0.5) with a sharp shot every 90 s.
			for (int minute = 0; minute < 10; ++minute)
				for (int i = 0; i < 360; ++i, t += 0.25)
				{
					const bool sharp = (i % 360) < 8;
					tracker.Update(Frame(sharp ? 1.0 : 0.5, 0.2 + 0.1 * ((i / 40) % 2) + 0.0001 * i), t);
					Assert::AreEqual(1.0, tracker.Ratio(), L"a sharp shot within the window keeps native");
				}
			// Latch fixes (owner 2026-10-17): after the native evidence ends, the standard again (10 s or
			// 3 shots of consistent lower readings, no native reading since); native at once on the next
			// sharp frame. (A real 4K film's soft stretch reads native or no evidence, not 0.5: the
			// readings here are an upscale's.)
			SourceResolution::Tracker fixed;
			t = 0.0;
			double sharpEnded = -1.0;
			for (int minute = 0; minute < 10; ++minute)
				for (int i = 0; i < 360; ++i, t += 0.25)
				{
					const bool sharp = (i % 360) < 8;
					fixed.Update(Frame(sharp ? 1.0 : 0.5, 0.2 + 0.1 * ((i / 40) % 2) + 0.0001 * i), t);
					if (sharp) { Assert::AreEqual(1.0, fixed.Ratio(), L"native at once on a sharp frame"); sharpEnded = t; }
					else if (t - sharpEnded > 10.6) Assert::AreEqual(0.5, fixed.Ratio(), 1e-9, L"declared again within 10 s of the sharp shot");
				}
		}

		TEST_METHOD(TrackerDisengagesOnSkipsSourceChangesAndPauses)
		{
			auto engaged = [](SourceResolution::Tracker& tracker, double& t) {
				for (int shot = 0; shot < 20; ++shot)
					for (int i = 0; i < 16; ++i, t += 0.25)
						tracker.Update(Frame(0.5, 0.2 + 0.1 * (shot % 2) + 0.001 * i), t);
				Assert::AreEqual(0.5, tracker.Ratio(), 1e-9);
			};
			SourceResolution::Tracker tracker;
			double t = 0.0;
			engaged(tracker, t);
			// Reported discontinuity (seek, format change, signal loss, resync).
			tracker.Discontinuity("seek");
			Assert::AreEqual(1.0, tracker.Ratio(), L"native after a seek");
			Assert::AreEqual(0.0, tracker.EvidenceSeconds());
			Assert::AreEqual(std::string("seek"), tracker.LastDiscontinuity());
			// Evidence starts again from nothing.
			tracker.Update(Frame(0.5, 0.2), t += 0.25);
			Assert::AreEqual(1.0, tracker.Ratio());

			// Unreported skip: the clock jumps (either way).
			engaged(tracker, t);
			tracker.Update(Frame(0.5, 0.2), t - 30.0);
			Assert::AreEqual(1.0, tracker.Ratio(), L"time going backwards");
			t -= 30.0;
			engaged(tracker, t);
			t += 10.0;
			tracker.Update(Frame(0.5, 0.3), t);
			Assert::AreEqual(1.0, tracker.Ratio(), L"a gap");

			// A pause: the same frame repeated for minutes builds nothing.
			SourceResolution::Tracker paused;
			double p = 0.0;
			// Three shots of 2 s: below the standard evidence time, which only the pause could fill.
			for (int shot = 0; shot < 3; ++shot)
				for (int i = 0; i < 8; ++i, p += 0.25)
					paused.Update(Frame(0.5, 0.2 + 0.1 * (shot % 2) + 0.001 * i), p);
			const double before = paused.EvidenceSeconds();
			Assert::IsTrue(before < SourceResolution::Tracker::Settings{}.minimumSeconds, L"the run-up stays below the evidence time");
			for (int i = 0; i < 2000; ++i, p += 0.25) paused.Update(Frame(0.5, 0.777), p);   // identical frames
			Assert::IsTrue(paused.EvidenceSeconds() - before < 0.5, L"a repeated frame adds no time");
			for (int i = 0; i < 2000; ++i, p += 0.25) paused.Update(Frame(0.5, 0.1 + 0.0001 * i), p, true);   // flagged repeats
			Assert::IsTrue(paused.EvidenceSeconds() - before < 0.5, L"flagged repeats add no time");
			Assert::AreEqual(1.0, paused.Ratio(), L"a pause never builds a lower reading");

			// Flat / dark frames carry no evidence either.
			SourceResolution::Tracker dark;
			double d = 0.0;
			for (int i = 0; i < 4000; ++i, d += 0.25) dark.Update(Frame(0.5, 0.06 + 0.001 * (i % 50), 0), d);
			Assert::AreEqual(1.0, dark.Ratio());
			Assert::AreEqual(0.0, dark.EvidenceSeconds());
		}

		// Variable-bitrate streams (owner 2026-10-16: "with variable bitrate streams we
		// need to make sure we properly detect"). A starved frame can lose an upscale's
		// coherence and read none found; it must not count as native detail.
		TEST_METHOD(DetailAboveSeparatesStarvedFramesFromNativeDetail)
		{
			const double margin = SourceResolution::Tracker::Settings{}.detailMarginDecades;
			struct K { const char* name; const Kernel* kernel; };
			const K kernels[] = { { "lanczos3", &kLanczos3 }, { "catmull", &kCatmullRom }, { "mitchell", &kMitchell }, { "bilinear", &kBilinear } };
			auto read = [&](double ratio, const Kernel& kernel, double defocus, double grain, double q, int block) {
				return ReadScene([&](unsigned seed) {
					std::vector<float> t = Tile(Scene(seed + 30, defocus), ratio, kernel, grain, 1023, seed);
					CodeBlocks(t, kTile, q, 1023, block, true);
					return t; });
			};
			std::map<double, double> sharpNativeLowest, upscaleHighest;   // per rate in question
			double codingSpread = 0.0;
			// Native 4K, sharp to soft, clean to moderately coded: detail above every rate it could be asked about.
			for (double defocus : { 0.0, 0.6 })
				for (double q : { 0.0, 2.0, 4.0 })
					for (int block : { 8, 32 })
					{
						if (q == 0.0 && block == 32) continue;
						const SourceResolution::FrameReading r = read(1.0, kLanczos3, defocus, 0.5 / 255.0, q, block);
						for (double inQuestion : { 0.5, 1440.0 / 2160, 0.75 })
						{
							const double d = SourceResolution::DetailAbove(r, inQuestion);
							char line[160];
							snprintf(line, sizeof(line), "native defocus %.1f q%.0f b%d: ratio %.3f, detail above %.3f = %.2f decades\n", defocus, q, block, r.ratio, inQuestion, d);
							Logger::WriteMessage(line);
							if (defocus == 0.0)
								sharpNativeLowest[inQuestion] = sharpNativeLowest.count(inQuestion) ? (std::min)(sharpNativeLowest[inQuestion], d) : d;
						}
					}
			// Upscales, any kernel, clean or coded hard: no detail above their own rate.
			for (double ratio : { 0.5, 1440.0 / 2160, 0.75 })
				for (const K& k : kernels)
				{
					double lo = 1e9, hi = -1e9;
					for (double q : { 0.0, 4.0, 12.0 })
					{
						const SourceResolution::FrameReading r = read(ratio, *k.kernel, 0.0, 0.0, q, q > 4.0 ? 32 : 8);
						const double d = SourceResolution::DetailAbove(r, ratio);
						char line[160];
						snprintf(line, sizeof(line), "up %.3f %-8s q%-2.0f: ratio %.3f, detail above %.2f decades\n", ratio, k.name, q, r.ratio, d);
						Logger::WriteMessage(line);
						const double key = ratio == 0.5 ? 0.5 : ratio == 0.75 ? 0.75 : 1440.0 / 2160;
						upscaleHighest[key] = upscaleHighest.count(key) ? (std::max)(upscaleHighest[key], d) : d;
						lo = (std::min)(lo, d);
						hi = (std::max)(hi, d);
					}
					codingSpread = (std::max)(codingSpread, hi - lo);
				}
			for (const auto& entry : upscaleHighest)
			{
				char line[160];
				snprintf(line, sizeof(line), "rate %.3f: sharp native lowest %.2f, upscale highest %.2f (margin %.2f)\n", entry.first, sharpNativeLowest[entry.first], entry.second, margin);
				Logger::WriteMessage(line);
				Assert::IsTrue(sharpNativeLowest[entry.first] > entry.second + margin, L"sharp 4K stands above every upscale at that rate by more than the margin");
			}
			char spread[96];
			snprintf(spread, sizeof(spread), "coding moves an upscale's level by %.3f decades at most\n", codingSpread);
			Logger::WriteMessage(spread);
			Assert::IsTrue(codingSpread < margin, L"coding (to starved) adds no detail above: a starved frame stays at its stream's level");
			// Unknown (no spectra: the tracker tests' frames) is detail.
			Assert::IsTrue(std::isinf(SourceResolution::DetailAbove(Frame(1.0, 0.3), 0.5)));
		}

		TEST_METHOD(VariableBitrateStreamsReadTheirSource)
		{
			// A simulated stream: shots of 6 s, each at its own bitrate (the coder's q from
			// near transparent to starved) and transform size, I-frames every fourth frame
			// coded finer than the P/B frames between, deblocked. Analysed at 2 Hz like VP.
			struct Source { const char* name; double ratio; const Kernel* kernel; };
			const Source sources[] = { { "native", 1.0, &kLanczos3 }, { "1080 catmull", 0.5, &kCatmullRom },
				{ "1080 lanczos", 0.5, &kLanczos3 }, { "1440 bilinear", 1440.0 / 2160, &kBilinear } };
			const double shotQ[] = { 1.0, 6.0, 2.0, 14.0, 4.0, 10.0, 0.5, 16.0, 3.0, 8.0, 12.0, 2.0 };
			const int shotBlock[] = { 8, 16, 8, 32, 16, 32, 8, 32, 8, 16, 32, 8 };
			for (const Source& src : sources)
			{
				SourceResolution::Tracker tracker;
				double t = 0.0;
				int frames = 0, readLower = 0, readNone = 0, wrong = 0;
				double lowestRead = 1.0, highestRead = 0.0;
				int odd = 0;
				double declaredAt = -1.0;
				for (int shot = 0; shot < 12; ++shot)
				{
					std::vector<std::vector<float>> base;
					for (unsigned i = 0; i < 4; ++i)
					{
						std::vector<float> tile = Tile(Scene(200 + 11 * shot + i), src.ratio, *src.kernel, 0.5 / 255.0, 1023, i + 1);
						if (shot % 2) for (float& v : tile) v = (std::min)(1.0f, v + 0.2f);   // a cut between shots (above the frame steps)
						base.push_back(std::move(tile));
					}
					for (int f = 0; f < 12; ++f, t += 0.5)
					{
						const double q = shotQ[shot] * (f % 4 == 0 ? 0.6 : 1.3);
						std::vector<std::vector<float>> tiles = base;
						for (std::vector<float>& tile : tiles)
						{
							// Not a repeat: a step the coder cannot quantise away (a DC step of 4 codes x the block).
							for (float& v : tile) v = (std::min)(1.0f, v + static_cast<float>(4 * f) / 1023.0f);
							CodeBlocks(tile, kTile, q, 1023, shotBlock[shot], true);
						}
						const SourceResolution::FrameReading r = ReadTiles(tiles);
						++frames;
						readLower += r.ratio < 1.0;
						readNone += r.ratio >= 1.0;
						if (r.informative()) { lowestRead = (std::min)(lowestRead, r.ratio); highestRead = (std::max)(highestRead, r.ratio); }
						if (r.informative() && std::fabs(r.ratio - src.ratio) > 0.01 && odd++ < 6)
						{
							char what[96];
							snprintf(what, sizeof(what), "  odd: %s shot %d frame %d q %.1f b%d", src.name, shot, f, q, shotBlock[shot]);
							Log(what, r);
						}
						tracker.Update(r, t);
						const double now = tracker.Ratio();
						if (src.ratio < 1.0 && now < 1.0 && declaredAt < 0) declaredAt = t;
						if (now < 1.0 && std::fabs(now - src.ratio) > 0.01) ++wrong;
					}
				}
				char line[200];
				snprintf(line, sizeof(line), "%-14s frames %d: read lower %d, none found %d (starved %llu), readings %.3f..%.3f; shots %d, evidence %.1f s; declared %s at %.1f s; final %.3f\n",
					src.name, frames, readLower, readNone, tracker.Starved(), lowestRead, highestRead, tracker.Shots(), tracker.EvidenceSeconds(),
					tracker.Ratio() < 1.0 ? "yes" : "no", declaredAt, tracker.Ratio());
				Logger::WriteMessage(line);
				Assert::AreEqual(0, wrong, L"never a wrong lower reading");
				if (src.ratio >= 1.0)
					Assert::AreEqual(1.0, tracker.Ratio(), L"native 4K at any bitrate stays native");
				else
				{
					Assert::IsTrue(declaredAt >= 0.0 && declaredAt <= 45.0, L"an upscaled stream is declared despite its starved shots");
					Assert::AreEqual(src.ratio, tracker.Ratio(), 0.01, L"and stays declared through them");
				}
			}
		}

		TEST_METHOD(StreamSwitchingRenditionsWithoutACut)
		{
			// Adaptive streaming changes rendition mid-shot (no cut): 4K -> the 1080
			// rendition when the bandwidth falls, back when it recovers. Down: the lower
			// reading once the native evidence has left the window; up: native at once.
			auto frame = [&](double ratio, unsigned seed, int f) {
				std::vector<std::vector<float>> tiles;
				for (unsigned i = 0; i < 4; ++i)
				{
					std::vector<float> tile = Tile(Scene(400 + seed * 7 + i), ratio, kCatmullRom, 0.5 / 255.0, 1023, i + 1);
					for (float& v : tile) v = (std::min)(1.0f, v + static_cast<float>((f % 8) + (seed % 2) * 100) / 1023.0f);
					CodeBlocks(tile, kTile, 3.0, 1023, 16, true);
					tiles.push_back(std::move(tile));
				}
				return ReadTiles(tiles);
			};
			for (const bool fixes : { false, true })
			{
			SourceResolution::Tracker::Settings settings;
			settings.latchFixes = fixes;
			SourceResolution::Tracker tracker(settings);
			double t = 0.0;
			// 33 s of the 4K rendition (shots every 6 s); the switch lands mid-shot, as a real one does.
			for (int i = 0; i < 66; ++i, t += 0.5) tracker.Update(frame(1.0, i / 12, i), t);
			Assert::AreEqual(1.0, tracker.Ratio());
			// The 1080 rendition, the same shots continuing.
			double declaredAt = -1.0;
			const double switchedAt = t;
			for (int i = 66; i < 66 + 2 * static_cast<int>(settings.windowSeconds + 40); ++i, t += 0.5)
			{
				tracker.Update(frame(0.5, i / 12, i), t);
				if (declaredAt < 0 && tracker.Ratio() < 1.0) declaredAt = t;
			}
			char line[160];
			snprintf(line, sizeof(line), "down-switch declared %.1f s after the switch (window %.0f s, latch fixes %s, rendition changes %llu)\n",
				declaredAt - switchedAt, settings.windowSeconds, fixes ? "on" : "off", tracker.RenditionChanges());
			Logger::WriteMessage(line);
			Assert::AreEqual(0.5, tracker.Ratio(), 0.01, L"the 1080 rendition is declared");
			// Planner F12: the rendition change is recognised (the same shot's detail above the
			// lower rate fell), so the lower reading needs only 10 s of evidence. With the latch fixes the
			// standard itself restarts after the native readings, so it may declare first.
			if (!fixes) Assert::IsTrue(tracker.RenditionChanges() >= 1, L"a rendition change was recognised");
			Assert::IsTrue(declaredAt - switchedAt <= 15.0, L"declared within about 15 s of the switch");
			// Back to 4K: native on its first frame.
			const int shotNow = static_cast<int>((t / 0.5)) / 12;
			tracker.Update(frame(1.0, shotNow, 3), t += 0.5);
			Assert::AreEqual(1.0, tracker.Ratio(), L"the 4K rendition returns native at once");
			}
		}

		// Planner G1 (2026-10-16): periodic and symmetric content at native 4K - its
		// harmonics are phase-locked, which is what mirror coherence measures. No pattern
		// may read lower, on both axes or on one.
		TEST_METHOD(PeriodicNativeContentReadsNative)
		{
			struct Pattern { const char* name; std::function<double(int, int)> f; };
			const double tau = 2.0 * kPi;
			std::vector<Pattern> patterns = {
				{ "zone plate", [&](int x, int y) { const double dx = x - 128.0, dy = y - 128.0; return 0.5 + 0.35 * std::cos(tau * (dx * dx + dy * dy) / 1400.0); } },
				{ "fence period 10", [](int x, int) { return (x % 10) < 3 ? 0.85 : 0.2; } },
				{ "fence period 7", [](int x, int) { return (x % 7) < 2 ? 0.8 : 0.25; } },
				{ "grille 12 x 9", [](int x, int y) { return ((x % 12) < 2 || (y % 9) < 2) ? 0.15 : 0.7; } },
				{ "bricks 24 x 10", [](int x, int y) { const int row = y / 10; const int xx = (x + (row % 2) * 12) % 24; return (y % 10 == 0 || xx == 0) ? 0.3 : 0.65; } },
				{ "blinds period 14 (soft)", [&](int, int y) { return 0.45 + 0.3 * std::sin(tau * y / 14.0) + 0.1 * std::sin(tau * 2 * y / 14.0); } },
				{ "text columns", [](int x, int y) {
					const int cx = x % 9, cy = y % 16, glyph = ((x / 9) * 7 + (y / 16) * 13) % 5;
					return (cy < 12 && cx < 6 && ((cx + cy + glyph) % 3 == 0)) ? 0.1 : 0.9; } },
				{ "fence period 16 + grain", [](int x, int y) { return ((x % 16) < 4 ? 0.8 : 0.3) + 0.02 * std::sin(x * 12.9898 + y * 78.233); } },
			};
			int fired = 0;
			for (const Pattern& pattern : patterns)
			{
				std::vector<std::vector<float>> tiles;
				for (int t = 0; t < 4; ++t)
				{
					std::vector<float> tile(static_cast<size_t>(kTile) * kTile);
					for (int y = 0; y < kTile; ++y)
						for (int x = 0; x < kTile; ++x)
							tile[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, pattern.f(x + t * 37, y + t * 23))) * 1023.0) / 1023.0);
					tiles.push_back(std::move(tile));
				}
				const SourceResolution::FrameReading r = ReadTiles(tiles);
				Log(pattern.name, r);
				{
					char pk[96];
					snprintf(pk, sizeof(pk), "  peakiness %.1f\n", r.peakiness);
					Logger::WriteMessage(pk);
				}
				// Planner Q5: exactly periodic patterns are left out (the zone plate is a chirp,
				// not a repeat); without that guard the three soft guards still hold them native.
				if (std::string(pattern.name) != "zone plate")
					Assert::IsTrue(r.periodicTiles >= 3, (L"exactly periodic, left out: " + std::wstring(pattern.name, pattern.name + strlen(pattern.name))).c_str());
				const SourceResolution::FrameReading off = ReadTiles(tiles, 1023, true, false);
				fired += off.informative() && (off.ratio < 1.0 || off.ratioV < 1.0 || off.ratioH < 1.0) ? 1 : 0;
				const bool lower = r.informative() && (r.ratio < 1.0 || r.ratioV < 1.0 || r.ratioH < 1.0);
				fired += lower ? 1 : 0;
				if (lower)
				{
					char line[160];
					snprintf(line, sizeof(line), "  FIRED: %s reads %.3f (height %.3f, width %.3f); floors v %.3f h %.3f\n", pattern.name, r.ratio, r.ratioV, r.ratioH, r.vertical.floor, r.horizontal.floor);
					Logger::WriteMessage(line);
					std::string curve = "  curve v:";
					const size_t step = (std::max)(size_t{ 1 }, r.verticalCurve.size() / 32);
					for (size_t m2 = r.verticalCurve.size() / 8; m2 < r.verticalCurve.size(); m2 += step)
					{
						char v[16];
						snprintf(v, sizeof(v), " %.2f", r.verticalCurve[m2]);
						curve += v;
					}
					Logger::WriteMessage((curve + "\n").c_str());
				}
			}
			Assert::AreEqual(0, fired, L"periodic native content reads native on every axis");
		}

		// Planner G3: two-step upscales (720 -> 1080 -> 2160, 480 -> 1080 -> 2160) read
		// the lowest rate, or native - never the intermediate 1080.
		TEST_METHOD(TwoStepUpscaleReadsTheLowestRateOrNative)
		{
			for (const double first : { 720.0 / 1080.0, 480.0 / 1080.0 })
			{
				const double lowest = first * 0.5;   // in the 4K frame
				const SourceResolution::FrameReading r = ReadScene([&](unsigned seed) {
					// The scene mastered at the lowest rate, upscaled to the 1080 rate, then to 4K
					// (Catmull-Rom both times): sampled from a scene at `lowest`, through `first`.
					const Scene scene(seed);
					const int n1 = kTile / 2 + 16, nLow = static_cast<int>(std::ceil(n1 * first)) + 16;
					const std::vector<double> low = scene.Sample(static_cast<int>(500 * first), static_cast<int>(350 * first), nLow, nLow);
					auto resample = [&](const std::vector<double>& src, int ns, double ratio, int nd) {
						std::vector<double> rows(static_cast<size_t>(ns) * nd), out(static_cast<size_t>(nd) * nd);
						auto line = [&](const double* in, int stride, double* o, int ostride) {
							for (int i = 0; i < nd; ++i)
							{
								const double u = (i + 0.5) * ratio - 0.5 + 4.0;
								const int c = static_cast<int>(std::floor(u));
								double sum = 0, wsum = 0;
								for (int k = c - 2; k <= c + 3; ++k)
								{
									if (k < 0 || k >= ns) continue;
									const double w = kCatmullRom(u - k);
									sum += w * in[static_cast<size_t>(k) * stride];
									wsum += w;
								}
								o[static_cast<size_t>(i) * ostride] = wsum != 0 ? sum / wsum : 0;
							}
						};
						for (int y = 0; y < ns; ++y) line(&src[static_cast<size_t>(y) * ns], 1, &rows[static_cast<size_t>(y) * nd], 1);
						for (int x = 0; x < nd; ++x) line(&rows[x], nd, &out[x], nd);
						return out;
					};
					const std::vector<double> mid = resample(low, nLow, first, n1);
					const std::vector<double> top = resample(mid, n1, 0.5, kTile);
					std::vector<float> t(static_cast<size_t>(kTile) * kTile);
					for (size_t i = 0; i < t.size(); ++i) t[i] = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, top[i])) * 1023.0) / 1023.0);
					return t; });
				char name[64];
				snprintf(name, sizeof(name), "two-step via 1080, lowest %.3f", lowest);
				Log(name, r);
				const bool ok = r.ratio >= 1.0 || std::fabs(r.ratio - lowest) <= 0.02;
				Assert::IsTrue(ok, L"the lowest rate or native, never the intermediate");
			}
		}

		// Planner G8: a documentary - native 4K interviews and 480p archive every other shot.
		// Native at once on the interviews; no thrashing (at most one change a minute).
		TEST_METHOD(AlternatingNativeAndArchiveShotsDoNotThrash)
		{
			SourceResolution::Tracker tracker;
			double t = 0.0, last = 1.0;
			int changes = 0;
			for (int shot = 0; shot < 40; ++shot)          // 40 shots of 6 s: four minutes
				for (int i = 0; i < 24; ++i, t += 0.25)
				{
					const bool archive = shot % 2 == 1;
					tracker.Update(Frame(archive ? 480.0 / 2160.0 : 1.0, 0.2 + 0.1 * (shot % 2) + 0.001 * i), t);
					if (std::fabs(tracker.Ratio() - last) > 1e-9) { ++changes; last = tracker.Ratio(); }
					if (!archive) Assert::AreEqual(1.0, tracker.Ratio(), L"native on the interviews");
				}
			char line[96];
			snprintf(line, sizeof(line), "alternating shots: %d changes in %.0f s\n", changes, t);
			Logger::WriteMessage(line);
			Assert::IsTrue(changes <= static_cast<int>(t / 60.0), L"at most one change a minute");
		}

		// Planner G10: a long dark film - most frames carry no evidence; native throughout,
		// and one bright upscaled shot does not declare.
		TEST_METHOD(LongDarkFilmStaysNative)
		{
			SourceResolution::Tracker tracker;
			double t = 0.0;
			for (int minute = 0; minute < 20; ++minute)
				for (int i = 0; i < 240; ++i, t += 0.25)
				{
					const bool brightUpscaledShot = minute == 10 && i < 40;   // 10 s of one upscaled shot
					const bool dark = !brightUpscaledShot && (i % 60) >= 4;  // most frames dark
					tracker.Update(Frame(brightUpscaledShot ? 0.5 : 1.0, (brightUpscaledShot ? 0.4 : 0.07) + 0.0005 * i, dark ? 0 : 4), t);
					Assert::AreEqual(1.0, tracker.Ratio(), L"native through the dark film and the single bright upscaled shot");
				}
		}

		// Planner G11: a 30 s freeze on an upscaled shot - repeated frames add nothing:
		// neither declares nor resets.
		TEST_METHOD(FreezeFrameNeitherDeclaresNorResets)
		{
			SourceResolution::Tracker tracker;
			double t = 0.0;
			// Two upscaled shots (not yet enough to declare).
			for (int shot = 0; shot < 2; ++shot)
				for (int i = 0; i < 16; ++i, t += 0.25)
					tracker.Update(Frame(0.5, 0.2 + 0.1 * shot + 0.001 * i), t);
			const double evidence = tracker.EvidenceSeconds();
			const int shots = tracker.Shots();
			// 30 s frozen (identical frames), then flagged repeats.
			for (int i = 0; i < 120; ++i, t += 0.25) tracker.Update(Frame(0.5, 0.777), t);
			Assert::AreEqual(1.0, tracker.Ratio(), L"the freeze does not declare");
			Assert::IsTrue(tracker.EvidenceSeconds() - evidence < 0.5, L"no evidence time from the freeze");
			Assert::IsTrue(tracker.Shots() >= shots, L"the freeze does not reset the evidence");
			Assert::AreEqual(0ull, tracker.Discontinuities(), L"no discontinuity from a freeze at the normal frame rate");
		}

		// Planner G16: effective bit depth with dither. A 10-bit master made from 8-bit with
		// noise-shaped dither uses every code: reads 10 (the dither is the extra bit). A
		// true 8-bit picture with a small temporal dither (a player's to 10 bits) is
		// reported as measured - the per-frame reading cannot see that it is temporal.
		TEST_METHOD(EffectiveBitsWithDither)
		{
			auto ramp = [](unsigned seed, double ditherAmplitude) {
				std::mt19937 rng(seed);
				std::uniform_real_distribution<double> u(-0.5, 0.5);
				std::vector<float> t(static_cast<size_t>(kTile) * kTile);
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
					{
						const double v = 0.15 + 0.6 * (x + y) / (2.0 * kTile) + 0.01 * std::sin(0.05 * x * (seed + 1));
						const double eight = std::round(v * 255.0) / 255.0;   // 8-bit content
						const double out = eight + ditherAmplitude * u(rng) / 255.0;   // dither in 8-bit steps
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, out)) * 1023.0) / 1023.0);
					}
				return t;
			};
			const SourceResolution::FrameReading full = ReadScene([&](unsigned seed) { return ramp(seed, 1.0); });     // a full 8-bit step of dither
			const SourceResolution::FrameReading quarterStep = ReadScene([&](unsigned seed) { return ramp(seed, 0.25); });   // a quarter step (temporal, small)
			char line[160];
			snprintf(line, sizeof(line), "8-bit + full-step dither in 10 bits: %.2f bits; + quarter-step dither: %.2f bits\n", full.effectiveBits, quarterStep.effectiveBits);
			Logger::WriteMessage(line);
			Assert::IsTrue(full.effectiveBits >= 9.5, L"dithered to 10 bits: the dither is the extra bit");
			Assert::IsTrue(quarterStep.effectiveBits <= 9.5, L"a quarter-step dither leaves most codes empty: reads close to 8");
		}

		// Planner G17: clean low-detail content (flat animation, a white studio) - few blocks,
		// no detail - must not read 'poor' (the debander would turn up on nothing wrong).
		TEST_METHOD(CleanLowDetailContentIsNotPoor)
		{
			auto cartoon = [](unsigned seed) {
				std::vector<float> t(static_cast<size_t>(kTile) * kTile);
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
					{
						// Flat colour regions with clean (anti-aliased) edges and a smooth gradient sky.
						const double cx = x - 128.0 - 10.0 * seed, cy = y - 140.0;
						const double d = std::sqrt(cx * cx + cy * cy) - 60.0;
						const double edge = 0.5 - 0.5 * std::tanh(d / 1.2);
						const double sky = 0.55 + 0.2 * y / kTile;
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round((sky * (1 - edge) + 0.25 * edge) * 1023.0) / 1023.0);
					}
				return t;
			};
			auto studio = [](unsigned) {
				std::vector<float> t(static_cast<size_t>(kTile) * kTile);
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round((0.86 + 0.03 * std::sin(x * 0.01) * std::cos(y * 0.013)) * 1023.0) / 1023.0);
				return t;
			};
			const SourceResolution::FrameReading a = ReadScene(cartoon);
			const SourceResolution::FrameReading b = ReadScene(studio);
			char line[160];
			snprintf(line, sizeof(line), "flat animation: quality %.2f (blockiness %.2f, band %.3f); white studio: quality %.2f (band %.3f)\n",
				a.bitrateQuality, a.coding.blockiness, a.bandShare, b.bitrateQuality, b.bandShare);
			Logger::WriteMessage(line);
			Assert::IsTrue(a.bitrateQuality >= 0.8, L"clean flat animation is not poor");
			Assert::IsTrue(b.bitrateQuality >= 0.8, L"a clean white studio is not poor");
		}

		// Owner 2026-10-16 ("what about with the subtitles"): a player that upscales 1080p
		// video draws its own subtitles at 4K - sharp text over a soft picture. Text in a
		// tile may make a frame read native (the safe direction) but never a wrong rate.
		TEST_METHOD(SubtitleTextOverAnUpscaleNeverReadsAWrongRate)
		{
			const int tiles = 8;   // the monitor's 4 x 2
			std::vector<std::vector<float>> base;
			for (int i = 0; i < tiles; ++i) base.push_back(Tile(Scene(static_cast<unsigned>(i + 1)), 0.5, kLanczos3, 0.0, 1023, i + 1));
			int wrong = 0;
			for (const int textHeight : { 40, 56, 80 })
				for (const int withText : { 0, 1, 2, 4, 8 })
				{
					std::vector<std::vector<float>> frame = base;
					for (int i = 0; i < withText; ++i)
						SubtitleTextTestPattern::Draw(frame[static_cast<size_t>(i)], kTile, kTile, 0, kTile, 150, textHeight, 50u + i);
					const SourceResolution::FrameReading r = ReadTiles(frame);
					const SourceResolution::FrameReading off = ReadTiles(frame, 1023, false);
					char name[80];
					snprintf(name, sizeof(name), "text %d px in %d/8 tiles", textHeight, withText);
					Log(name, r);
					snprintf(name, sizeof(name), "  (guard off)");
					Log(name, off);
					// With the guard: the upscale's rate, or native when every tile holds text.
					const bool ok = std::fabs(r.ratio - 0.5) < 0.03 || (withText == tiles && r.ratio >= 0.9);
					if (!ok) ++wrong;
					Assert::IsTrue(off.ratio >= 0.5 - 0.03, L"even without the guard never below the true rate (no detail lost)");
					if (withText == 0) Assert::AreEqual(0.5, r.ratio, 0.03, L"without text: the upscale reads 0.5");
				}
			Assert::AreEqual(0, wrong, L"with the guard, subtitle text leaves the upscale's reading as it is");
		}

		// Planner Q6 (2026-10-16): the text guard on either axis - vertical text (a column of
		// glyphs) is left out too - and sharp points spread over the tile (a starfield, city
		// lights) are not taken for text.
		TEST_METHOD(TextGuardCatchesVerticalTextAndLeavesStarsAndLights)
		{
			// Vertical text: the subtitle pattern drawn across, then the tile transposed.
			std::vector<std::vector<float>> vertical;
			for (int i = 0; i < 4; ++i)
			{
				std::vector<float> t = Tile(Scene(static_cast<unsigned>(i + 1)), 0.5, kLanczos3, 0.0, 1023, i + 1);
				SubtitleTextTestPattern::Draw(t, kTile, kTile, 0, kTile, 150, 56, 70u + i);
				std::vector<float> transposed(t.size());
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x) transposed[static_cast<size_t>(x) * kTile + y] = t[static_cast<size_t>(y) * kTile + x];
				vertical.push_back(std::move(transposed));
			}
			const SourceResolution::FrameReading v = ReadTiles(vertical);
			Log("vertical text over an upscale", v);
			Assert::AreEqual(4, v.textTiles, L"vertical text is left out like horizontal text");
			// A starfield: sharp 1-2 px points, scattered, on a dark sky (native 4K).
			// City lights: small sharp squares scattered over the lower two thirds.
			auto points = [](unsigned seed, int count, int size, int top) {
				std::mt19937 rng(seed);
				std::uniform_int_distribution<int> px(0, kTile - size), py(top, kTile - size);
				std::uniform_real_distribution<double> bright(0.6, 0.95);
				std::vector<float> t(static_cast<size_t>(kTile) * kTile, static_cast<float>(64.0 / 1023.0));
				for (int i = 0; i < count; ++i)
				{
					const int x0 = px(rng), y0 = py(rng);
					const float b = static_cast<float>(std::round(bright(rng) * 1023.0) / 1023.0);
					for (int y = y0; y < y0 + size; ++y)
						for (int x = x0; x < x0 + size; ++x) t[static_cast<size_t>(y) * kTile + x] = b;
				}
				return t;
			};
			std::vector<std::vector<float>> stars, lights;
			for (int i = 0; i < 4; ++i)
			{
				stars.push_back(points(200u + i, 300, 1 + i % 2, 0));
				lights.push_back(points(300u + i, 160, 3, kTile / 3));
			}
			const SourceResolution::FrameReading s = ReadTiles(stars);
			const SourceResolution::FrameReading l = ReadTiles(lights);
			Log("starfield (native)", s);
			Log("city lights (native)", l);
			Assert::AreEqual(0, s.textTiles, L"a starfield is not text");
			Assert::AreEqual(0, l.textTiles, L"city lights spread over the tile are not text");
			Assert::IsTrue(s.ratio >= 0.9 && l.ratio >= 0.9, L"both read native (or no evidence)");
		}

		// Two minutes of an upscaled 1080p stream with the player's 4K subtitles on and off:
		// declared once, never thrown back to native by the text (a re-base switching on and
		// off with every subtitle would be visible).
		TEST_METHOD(SubtitlesComingAndGoingDoNotFlipTheDeclaration)
		{
			SourceResolution::Tracker tracker;
			const int tilesPerFrame = 4, shots = 30;
			const double framesPerSecond = 2.0, shotSeconds = 4.0;   // the monitor's 2 Hz
			double t = 0.0, declaredAt = -1.0;
			int flips = 0, textFrames = 0, textNative = 0, plainFrames = 0, plainLower = 0;
			double last = 1.0;
			std::mt19937 rng(11);
			std::normal_distribution<double> noise(0.0, 0.6 / 1023.0);
			for (int shot = 0; shot < shots; ++shot)
			{
				std::vector<std::vector<float>> plain, texted;
				for (int i = 0; i < tilesPerFrame; ++i)
				{
					plain.push_back(Tile(Scene(static_cast<unsigned>(1000 + shot * 10 + i)), 0.5, kLanczos3, 0.0, 1023, shot * 10 + i));
					// Each shot its own brightness (a cut the tracker sees).
					for (float& v : plain.back()) v = static_cast<float>((std::min)(1.0, (std::max)(0.0, v + 0.12 * ((shot % 3) - 1))));
					texted.push_back(plain.back());
					// Text in the lower tiles (half of them, as the monitor's lower row).
					if (i >= tilesPerFrame / 2)
						SubtitleTextTestPattern::Draw(texted.back(), kTile, kTile, 0, kTile, 150, 56, 300u + shot * 10 + i);
				}
				const int frames = static_cast<int>(shotSeconds * framesPerSecond);
				for (int f = 0; f < frames; ++f, t += 1.0 / framesPerSecond)
				{
					// Subtitles on for the second half of every other shot and through the odd ones' first half.
					const bool text = (shot % 2 == 0) ? f >= frames / 2 : f < frames / 2;
					std::vector<std::vector<float>> frame = text ? texted : plain;
					for (auto& tile : frame)
						for (float& v : tile) v = static_cast<float>(std::round((v + noise(rng)) * 1023.0) / 1023.0);
					const SourceResolution::FrameReading r = ReadTiles(frame);
					if (text) { ++textFrames; if (r.ratio >= 0.9) ++textNative; }
					else { ++plainFrames; if (std::fabs(r.ratio - 0.5) < 0.03) ++plainLower; }
					if (shot < 3)
					{
						char row[200];
						snprintf(row, sizeof(row), "  shot %d frame %d text %d: ratio %.3f mean %.3f tiles %d/%d; tracker candidate %.3f shots %d evidence %.1f s\n",
							shot, f, text ? 1 : 0, r.ratio, r.mean, r.informativeTiles, r.tiles, tracker.Candidate(), tracker.Shots(), tracker.EvidenceSeconds());
						Logger::WriteMessage(row);
					}
					tracker.Update(r, t);
					if (tracker.Ratio() != last)
					{
						if (last < 1.0) ++flips;   // a declared rate thrown back
						last = tracker.Ratio();
						if (last < 1.0 && declaredAt < 0) declaredAt = t;
					}
				}
			}
			char line[200];
			snprintf(line, sizeof(line), "plain frames reading 0.5 %d/%d; subtitled frames reading native %d/%d; declared %.2f at %.1f s; thrown back %d times; cuts %llu\n",
				plainLower, plainFrames, textNative, textFrames, tracker.Ratio(), declaredAt, flips, tracker.Cuts());
			Logger::WriteMessage(line);
			Assert::IsTrue(declaredAt >= 0.0, L"the upscale is declared despite the subtitles");
			Assert::AreEqual(0.5, tracker.Ratio(), 0.03, L"still declared at the end");
			Assert::AreEqual(0, flips, L"the subtitles never throw the declaration back to native");
		}

		// Planner Q7 (2026-10-16): false-positive scenarios before relying on 10 s / 3 shots (and
		// Fast, 5 s / 2 shots): soft native 4K with quick cutting must never be declared lower;
		// a 2.8K-sensor title genuinely is lower (it must read so - the fixture tells soft from
		// upsampled). Synthetic: quick cuts (2.5 s shots, 2 readings a second, 30 s), each shot
		// its own scene and brightness.
		TEST_METHOD(SoftNativeScenesWithQuickCutsAreNeverDeclaredLower)
		{
			struct Scenario { const char* name; std::function<std::vector<float>(unsigned seed, int frame)> tile; bool lower; };
			auto grade = [](std::vector<float>& t, double contrast, double lift, double grainCodes, unsigned seed) {
				std::mt19937 rng(seed);
				std::normal_distribution<double> g(0.0, 1.0);
				for (float& v : t)
				{
					double x = lift + contrast * (v - 0.45) + grainCodes / 1023.0 * g(rng);
					v = static_cast<float>(std::round((std::min)(1.0, (std::max)(0.0, x)) * 1023.0) / 1023.0);
				}
			};
			auto soft = [&](unsigned seed, int frame, double sigma, double contrast, double lift, double grain) {
				std::vector<float> t = Tile(Scene(seed, sigma), 1.0, kLanczos3, 0.0, 1023, seed);
				grade(t, contrast, lift, grain, seed * 31u + static_cast<unsigned>(frame));
				return t;
			};
			const std::vector<Scenario> scenarios = {
				{ "diffusion / soft-lens film", [&](unsigned s0, int f) { return soft(s0, f, 2.5, 0.8, 0.45, 0.4); }, false },
				{ "fog / smoke", [&](unsigned s0, int f) { return soft(s0, f, 1.5, 0.25, 0.62, 0.4); }, false },
				{ "underwater haze", [&](unsigned s0, int f) { return soft(s0, f, 3.0, 0.35, 0.35, 0.6); }, false },
				{ "heavy rain (sharp streaks over a soft scene)", [&](unsigned s0, int f) {
					std::vector<float> t = soft(s0, f, 2.0, 0.6, 0.4, 0.4);
					std::mt19937 rng(s0 * 7u + static_cast<unsigned>(f));
					std::uniform_int_distribution<int> px(0, kTile - 1), py(0, kTile - 40);
					for (int i = 0; i < 90; ++i)
					{
						const int x0 = px(rng), y0 = py(rng);
						for (int k = 0; k < 30; ++k)
						{
							const int x = (std::min)(kTile - 1, x0 + k / 6), y = y0 + k;
							float& v = t[static_cast<size_t>(y) * kTile + x];
							v = static_cast<float>(std::round((std::min)(1.0, v + 0.25) * 1023.0) / 1023.0);
						}
					}
					return t; }, false },
				{ "night bokeh", [&](unsigned s0, int f) {
					std::vector<float> t = soft(s0, f, 4.0, 0.3, 0.1, 0.5);
					std::mt19937 rng(s0 * 11u);
					std::uniform_real_distribution<double> u(0.0, 1.0);
					for (int i = 0; i < 25; ++i)
					{
						const double cx = u(rng) * kTile, cy = u(rng) * kTile, r = 6.0 + 14.0 * u(rng), b = 0.4 + 0.5 * u(rng);
						for (int y = (std::max)(0, static_cast<int>(cy - r - 3)); y < (std::min)(kTile, static_cast<int>(cy + r + 3)); ++y)
							for (int x = (std::max)(0, static_cast<int>(cx - r - 3)); x < (std::min)(kTile, static_cast<int>(cx + r + 3)); ++x)
							{
								const double d = std::sqrt((x - cx) * (x - cx) + (y - cy) * (y - cy));
								const double a = 0.5 - 0.5 * std::tanh((d - r) / 1.5);   // a soft-edged disc
								float& v = t[static_cast<size_t>(y) * kTile + x];
								v = static_cast<float>(std::round((std::min)(1.0, v + a * b) * 1023.0) / 1023.0);
							}
					}
					return t; }, false },
				{ "dream softness (glow)", [&](unsigned s0, int f) {
					std::vector<float> t = soft(s0, f, 3.5, 0.7, 0.55, 0.3);
					for (float& v : t) v = static_cast<float>(std::round((std::min)(1.0, 0.7 * v + 0.3 * std::sqrt(v)) * 1023.0) / 1023.0);
					return t; }, false },
				{ "heavy grain on a soft image", [&](unsigned s0, int f) { return soft(s0, f, 2.5, 0.8, 0.45, 18.0); }, false },
				{ "2.8K title, sharp scaler (genuinely lower)", [&](unsigned s0, int f) {
					std::vector<float> t = Tile(Scene(s0), 2880.0 / 3840.0, kLanczos3, 0.0, 1023, s0);
					grade(t, 1.0, 0.45, 0.4, s0 * 31u + static_cast<unsigned>(f));
					return t; }, true },
				{ "2.8K-sensor title, lens softness (genuinely lower)", [&](unsigned s0, int f) {
					std::vector<float> t = Tile(Scene(s0, 0.6), 2880.0 / 3840.0, kCatmullRom, 0.0, 1023, s0);
					grade(t, 1.0, 0.45, 0.4, s0 * 31u + static_cast<unsigned>(f));
					return t; }, true } };
			SourceResolution::Tracker::Settings fast;
			fast.minimumShots = 2;
			fast.minimumSeconds = 5.0;
			int failures = 0;
			for (const Scenario& sc : scenarios)
			{
				SourceResolution::Tracker standard, quick(fast);
				double t = 0.0;
				int lowerFrames = 0, informative = 0, frames = 0;
				double declaredStandard = 1.0, declaredFast = 1.0;
				for (int shot = 0; shot < 12; ++shot)
				{
					const double offset = 0.08 * ((shot % 3) - 1);   // each shot its own level (a cut)
					for (int f = 0; f < 5; ++f, t += 0.5)
					{
						std::vector<std::vector<float>> tiles;
						for (int i = 0; i < 4; ++i)
						{
							std::vector<float> tile = sc.tile(static_cast<unsigned>(500 + shot * 10 + i), f);
							for (float& v : tile) v = static_cast<float>((std::min)(1.0, (std::max)(0.0, v + offset)));
							tiles.push_back(std::move(tile));
						}
						const SourceResolution::FrameReading r = ReadTiles(tiles);
						++frames;
						informative += r.informative() ? 1 : 0;
						lowerFrames += r.informative() && r.ratio < 0.9 ? 1 : 0;
						standard.Update(r, t);
						quick.Update(r, t);
						declaredStandard = (std::min)(declaredStandard, standard.Ratio());
						declaredFast = (std::min)(declaredFast, quick.Ratio());
					}
				}
				char line[240];
				snprintf(line, sizeof(line), "%-46s frames %d (informative %d, read lower %d); lowest declared: Standard %.3f, Fast %.3f\n",
					sc.name, frames, informative, lowerFrames, declaredStandard, declaredFast);
				Logger::WriteMessage(line);
				if (sc.lower)
				{
					// Distinguishable from the soft native scenes (which read lower on no frame);
					// not declaring it is the safe direction (the picture as captured) - logged.
					if (lowerFrames == 0) { ++failures; Logger::WriteMessage("  FAILED: the 2.8K title never reads lower\n"); }
					else if (declaredStandard >= 1.0) Logger::WriteMessage("  note: read lower on some frames but not declared (safe: left native)\n");
				}
				else if (declaredStandard < 1.0 || declaredFast < 1.0)
				{
					++failures;
					Logger::WriteMessage("  FAILED: soft native content was declared lower\n");
				}
			}
			Assert::AreEqual(0, failures, L"soft native scenes never declared lower (Standard and Fast); the 2.8K title reads lower");
		}

		// ---- Hunt 2 M2/M3 (source_coding_fixes): robust coding readings ----

		// The frame read with the robust readings on or off (Thresholds::codingFixes).
		static SourceResolution::FrameReading ReadCodingMode(const std::vector<std::vector<float>>& tiles, bool fixes, int codeMax = 1023)
		{
			std::vector<SourceResolution::Spectrum> spectra(tiles.size());
			for (size_t i = 0; i < tiles.size(); ++i)
			{
				Assert::IsTrue(SourceResolution::Analyse(tiles[i].data(), kTile, kTile, spectra[i], codeMax));
				spectra[i].coding = VpUnit::CodingEvidence::MeasureTile(tiles[i].data(), kTile, kTile, codeMax);
			}
			SourceResolution::Thresholds t;
			t.codeMaximum = codeMax;
			t.codingFixes = fixes;
			return SourceResolution::ReadFrame(spectra, t);
		}

		// A low-resolution picture (`low(x, y)` in its own pixels, 0..1, already at its own
		// depth), optionally coded in 8x8 blocks at that resolution, upscaled by 1 / ratio with
		// Catmull-Rom (centre aligned, any phase) and put into a 10-bit signal.
		template <typename Low>
		static std::vector<float> UpscaledTile(Low low, double ratio, double codeStep, double phase = 0.0)
		{
			const int m = ((static_cast<int>(std::ceil(kTile * ratio)) + 8 + 7) / 8) * 8;
			std::vector<float> lo(static_cast<size_t>(m) * m);
			for (int y = 0; y < m; ++y)
				for (int x = 0; x < m; ++x)
					lo[static_cast<size_t>(y) * m + x] = static_cast<float>(low(x, y));
			if (codeStep > 0) Code8x8(lo, m, codeStep, 1023);
			auto at = [&](int x, int y) {
				return static_cast<double>(lo[static_cast<size_t>((std::min)(m - 1, (std::max)(0, y))) * m + (std::min)(m - 1, (std::max)(0, x))]);
			};
			std::vector<double> rows(static_cast<size_t>(m) * kTile);
			for (int y = 0; y < m; ++y)
				for (int x = 0; x < kTile; ++x)
				{
					const double u = (x + 0.5) * ratio - 0.5 + phase;
					const int c = static_cast<int>(std::floor(u));
					double sum = 0, wsum = 0;
					for (int k = c - 1; k <= c + 2; ++k) { const double w = kCatmullRom(u - k); sum += w * at(k, y); wsum += w; }
					rows[static_cast<size_t>(y) * kTile + x] = sum / wsum;
				}
			std::vector<float> out(static_cast<size_t>(kTile) * kTile);
			for (int y = 0; y < kTile; ++y)
				for (int x = 0; x < kTile; ++x)
				{
					const double u = (y + 0.5) * ratio - 0.5 + phase;
					const int c = static_cast<int>(std::floor(u));
					double sum = 0, wsum = 0;
					for (int k = c - 1; k <= c + 2; ++k)
					{
						const int kk = (std::min)(m - 1, (std::max)(0, k));
						const double w = kCatmullRom(u - k);
						sum += w * rows[static_cast<size_t>(kk) * kTile + x];
						wsum += w;
					}
					const double v = (std::min)(1.0, (std::max)(0.0, sum / wsum));
					out[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round(v * 1023.0) / 1023.0);
				}
			return out;
		}

		// A gentle gradient (a sky): about 40 8-bit levels across the picture plus a slow wave.
		static double Sky(double x, double y, double scale, unsigned seed)
		{
			return 0.3 + 0.16 * (x + 0.4 * y) / (kTile * scale) + 0.01 * std::sin(0.03 * x / scale * (seed + 1));
		}

		// M2: upscaled 8-bit and 8-bit with dither read 8 bits; true 10-bit, also with grain,
		// reads 10. The earlier one-pixel occupancy read the upscale as 10.
		TEST_METHOD(CodingFixesEffectiveBitsUpscaledDitheredAndTrueTenBit)
		{
			std::vector<std::vector<float>> upscaled, dithered, ten, tenGrain;
			for (unsigned seed = 1; seed <= 4; ++seed)
			{
				upscaled.push_back(UpscaledTile([&](int x, int y) { return std::round(Sky(x, y, 0.5, seed) * 255.0) / 255.0; }, 0.5, 0.0, 0.1 * seed));
				std::mt19937 rng(seed);
				std::uniform_real_distribution<double> u(0.0, 1.0);
				std::normal_distribution<double> g(0.0, 1.0);
				std::vector<float> d(static_cast<size_t>(kTile) * kTile), t(d.size()), tg(d.size());
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
					{
						const double v = Sky(x, y, 1.0, seed);
						// A player's 8-bit dither: one code up or down on 10 % of the pixels.
						double eight = std::round(v * 255.0);
						const double r = u(rng);
						if (r < 0.05) eight -= 1.0; else if (r < 0.10) eight += 1.0;
						d[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round(eight / 255.0 * 1023.0) / 1023.0);
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round(v * 1023.0) / 1023.0);
						tg[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round((v + 1.5 * g(rng) / 1023.0) * 1023.0) / 1023.0);
					}
				dithered.push_back(d);
				ten.push_back(t);
				tenGrain.push_back(tg);
			}
			const auto up = ReadCodingMode(upscaled, true), upOld = ReadCodingMode(upscaled, false);
			const auto di = ReadCodingMode(dithered, true);
			const auto te = ReadCodingMode(ten, true), teg = ReadCodingMode(tenGrain, true);
			char line[220];
			snprintf(line, sizeof(line), "bits: upscaled 8-bit %.2f (earlier %.2f), dithered 8-bit %.2f, true 10-bit %.2f, 10-bit + grain %.2f\n",
				up.effectiveBits, upOld.effectiveBits, di.effectiveBits, te.effectiveBits, teg.effectiveBits);
			Logger::WriteMessage(line);
			Assert::IsTrue(up.effectiveBits > 0.0 && up.effectiveBits <= 9.0, L"8-bit upscaled into 10 bits reads below 9 (most pixels on the 8-bit grid)");
			Assert::IsTrue(upOld.effectiveBits >= 9.5, L"the earlier reading was fooled by the upscale's ramp codes (the test sees the fault)");
			Assert::IsTrue(di.effectiveBits > 0.0 && di.effectiveBits <= 8.5, L"8-bit with a one-code dither reads about 8");
			Assert::IsTrue(te.effectiveBits >= 9.6, L"true 10-bit reads 10");
			Assert::IsTrue(teg.effectiveBits >= 9.6, L"true 10-bit with grain reads 10");
		}

		// M3: an upscaled stream's coding grid (8-px blocks at 16, 24 or 12 px, any phase) is
		// found; a clean upscale and native texture are not called blocked.
		TEST_METHOD(CodingFixesFindUpscaledBlockGrids)
		{
			for (double ratio : { 1.0, 0.5, 2.0 / 3.0, 1.0 / 3.0 })
			{
				std::vector<std::vector<float>> coded, clean;
				for (unsigned seed = 1; seed <= 4; ++seed)
				{
					auto low = [&](int x, int y) {
						const double s = ratio;
						return 0.3 + 0.25 * (x + 0.6 * y) / (kTile * s) + 0.02 * std::sin(0.02 * x / s * seed);
					};
					coded.push_back(UpscaledTile(low, ratio, 24.0, 0.13 * seed));
					clean.push_back(UpscaledTile(low, ratio, 0.0, 0.13 * seed));
				}
				const auto c = ReadCodingMode(coded, true), cOld = ReadCodingMode(coded, false);
				const auto k = ReadCodingMode(clean, true);
				char line[220];
				snprintf(line, sizeof(line), "ratio %.3f: coded quality %.2f blockiness %.2f (earlier %.2f / %.2f) | clean quality %.2f blockiness %.2f band %.3f\n",
					ratio, c.bitrateQuality, c.coding.blockiness, cOld.bitrateQuality, cOld.coding.blockiness, k.bitrateQuality, k.coding.blockiness, k.bandShare);
				Logger::WriteMessage(line);
				Assert::IsTrue(c.bitrateQuality < 0.5, L"a coded picture reads low quality at any upscale");
				Assert::IsTrue(k.bitrateQuality > 0.8, L"a clean upscale reads clean");
				if (ratio == 1.0 / 3.0)
					Assert::IsTrue(cOld.bitrateQuality > 0.5, L"the earlier fixed 8/16-px grid was blind to a 24-px grid (the test sees the fault)");
			}
			// Native texture (the synthetic scene, with grain) is not a grid.
			const SourceResolution::FrameReading texture = ReadScene([&](unsigned seed) { return Tile(Scene(seed), 1.0, kLanczos3, 1.0 / 255.0, 1023, seed); });
			Assert::IsTrue(texture.coding.blockiness < 1.25, L"native texture reads unblocked");
			// A slow gradient steps one code at a fixed period (here every 10 px) along one axis:
			// quantisation, not a coding grid.
			std::vector<std::vector<float>> slow;
			for (unsigned seed = 1; seed <= 4; ++seed)
			{
				std::vector<float> t(static_cast<size_t>(kTile) * kTile);
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
						t[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round(400.0 + (x + seed) / 10.0) / 1023.0);
				slow.push_back(t);
			}
			Assert::IsTrue(ReadCodingMode(slow, true).coding.blockiness < 1.1, L"a slow one-axis gradient is not blocked");
		}

		// M3: band edges count with noise, toggles and a soft upscaled edge; grain on a flat
		// area and a true 10-bit gradient with grain are no bands.
		TEST_METHOD(CodingFixesCountNoisyBands)
		{
			std::vector<std::vector<float>> toggled, noisy, upscaled, grain, gradient;
			for (unsigned seed = 1; seed <= 4; ++seed)
			{
				std::mt19937 rng(seed);
				std::uniform_real_distribution<double> u(0.0, 1.0);
				std::normal_distribution<double> g(0.0, 1.0);
				std::vector<float> a(static_cast<size_t>(kTile) * kTile), b(a.size()), d(a.size()), e(a.size());
				for (int y = 0; y < kTile; ++y)
					for (int x = 0; x < kTile; ++x)
					{
						const double level = 100.0 + std::floor((x + 4 + 3 * seed) / 16.0);   // 8-bit bands 16 px wide
						double t = level;
						const double r = u(rng);
						if (r < 0.05) t -= 1.0; else if (r < 0.10) t += 1.0;               // 10 % one-code toggles
						a[static_cast<size_t>(y) * kTile + x] = static_cast<float>(t * 4.0 / 1023.0);
						const double n8 = std::round(100.0 + (x + 4 + 3 * seed) / 16.0 + 0.3 * g(rng));   // requantised noise
						b[static_cast<size_t>(y) * kTile + x] = static_cast<float>(n8 * 4.0 / 1023.0);
						d[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round(512.0 + 1.5 * g(rng)) / 1023.0);
						e[static_cast<size_t>(y) * kTile + x] = static_cast<float>(std::round(400.0 + x / 2.0 + 0.7 * g(rng)) / 1023.0);
					}
				toggled.push_back(a);
				noisy.push_back(b);
				grain.push_back(d);
				gradient.push_back(e);
				upscaled.push_back(UpscaledTile([&](int x, int) { return (100.0 + std::floor((x + 2 + seed) / 8.0)) / 255.0; }, 0.5, 0.0, 0.25));
			}
			const auto t = ReadCodingMode(toggled, true), tOld = ReadCodingMode(toggled, false);
			const auto n = ReadCodingMode(noisy, true), up = ReadCodingMode(upscaled, true), upOld = ReadCodingMode(upscaled, false);
			const auto gr = ReadCodingMode(grain, true), gd = ReadCodingMode(gradient, true);
			char line[260];
			snprintf(line, sizeof(line), "band share: toggled %.3f (earlier %.3f), noisy %.3f, upscaled %.3f (earlier %.3f), grain %.3f, 10-bit gradient + grain %.3f\n",
				t.bandShare, tOld.bandShare, n.bandShare, up.bandShare, upOld.bandShare, gr.bandShare, gd.bandShare);
			Logger::WriteMessage(line);
			Assert::IsTrue(t.bandShare >= 0.3, L"bands with one-code toggles count");
			Assert::IsTrue(tOld.bandShare < 0.15, L"the earlier exact two-level test missed them (the test sees the fault)");
			Assert::IsTrue(n.bandShare >= 0.2, L"bands with requantised noise count");
			Assert::IsTrue(up.bandShare >= 0.3, L"upscaled band edges (ramps) count");
			Assert::IsTrue(gr.bandShare < 0.03, L"grain on a flat area is no band");
			Assert::IsTrue(gd.bandShare < 0.03, L"a true 10-bit gradient with grain is no band");
			Assert::IsTrue(t.bitrateQuality < 0.5 && gd.bitrateQuality > 0.8, L"quality follows");
		}

		// M3 units: the grid period is found wherever it lies, with a spread boundary.
		TEST_METHOD(CodingFixesGridPeriodIsGeneral)
		{
			for (double period : { 8.0, 12.0, 16.0, 24.0, 12.5 })
				for (int width : { 1, 2, 3 })
				{
					std::vector<double> steps(255, 1.0);
					for (double b = 3.3; b < 255.0; b += period)
						for (int j = 0; j < width; ++j)
						{
							const int x = static_cast<int>(b) + j;
							if (x < 255) steps[static_cast<size_t>(x)] += 3.0 / width;
						}
					double found = 0.0;
					const double blockiness = VpUnit::CodingEvidence::GridBlockiness(steps, found);
					char line[120];
					snprintf(line, sizeof(line), "grid %.1f px, %d px wide: blockiness %.2f at %.2f px\n", period, width, blockiness, found);
					Logger::WriteMessage(line);
					Assert::IsTrue(blockiness > 2.0, L"the grid is found");
					const double multiple = found / period;
					Assert::IsTrue(std::fabs(multiple - std::round(multiple)) < 0.05 && std::round(multiple) >= 1.0, L"at its period (or a multiple)");
				}
			// One strong edge and smooth variation are no grid.
			std::vector<double> edge(255, 1.0);
			edge[100] = 40.0;
			double found = 0.0;
			Assert::IsTrue(VpUnit::CodingEvidence::GridBlockiness(edge, found) < 1.05, L"one edge is not a grid");
			std::vector<double> wave(255);
			for (int x = 0; x < 255; ++x) wave[static_cast<size_t>(x)] = 1.0 + 0.3 * std::sin(x * 0.05);
			Assert::IsTrue(VpUnit::CodingEvidence::GridBlockiness(wave, found) < 1.1, L"smooth variation is not a grid");
		}

		TEST_METHOD(DescribeIsGeneral)
		{
			Assert::AreEqual(std::string("native"), SourceResolution::Describe(1.0, 2160));
			Assert::AreEqual(std::string("~1080 (0.50)"), SourceResolution::Describe(0.5, 2160));
			Assert::AreEqual(std::string("~900 (0.42)"), SourceResolution::Describe(900.0 / 2160, 2160));
			Assert::AreEqual(std::string("~540 (0.50)"), SourceResolution::Describe(0.5, 1080), L"from the frame's own height");
		}

		// Latch precision (2026-10-17): a reading within the snap reach (kSnapBins of the tile's
		// sweep; readings measured within +0.52 bin) snaps to the exact rendition - an even size,
		// the simplest ratio to the frame - at both tile sizes. No list of classes: each rung
		// follows from the frame size and the reading alone.
		TEST_METHOD(SnapRatioDeclaresTheExactRendition)
		{
			struct Case { int frame, lines; };
			const Case cases[] = {
				{ 2160, 540 }, { 2160, 720 }, { 2160, 810 }, { 2160, 900 }, { 2160, 1080 }, { 2160, 1260 }, { 2160, 1440 }, { 2160, 1620 },
				{ 1080, 360 }, { 1080, 432 }, { 1080, 480 }, { 1080, 540 }, { 1080, 576 }, { 1080, 720 }, { 1080, 810 },
				{ 1920, 720 }, { 1920, 960 }, { 1920, 1280 }, { 1920, 1440 },   // widths: anamorphic DVD, 960, 720p, HDV
			};
			char line[200];
			for (const Case& c : cases)
				for (int tile : { 128, 256 })
				{
					const double truth = static_cast<double>(c.lines) / c.frame;
					const double bin = 1.0 / tile;
					for (double off : { -0.7, -0.52, -0.45, -0.3, -0.1, 0.0, 0.1, 0.3, 0.45, 0.52, 0.7 })
					{
						const double reading = truth + off * bin;
						const double snapped = SourceResolution::SnapRatio(reading, c.frame, tile);
						snprintf(line, sizeof(line), "%d of %d, tile %d, reading %+.2f bin (%.4f, %.1f lines): snapped %.6f (%.2f lines)",
							c.lines, c.frame, tile, off, reading, reading * c.frame, snapped, snapped * c.frame);
						const std::string text(line);
						Assert::AreEqual(truth, snapped, 0.0, std::wstring(text.begin(), text.end()).c_str());
					}
				}
			// Off any ladder (1000 of 2160 = 25/54): exact too while the reading is within about a
			// fifth of a bin; further out a simpler ratio within reach is taken (7/15 = 1008 lines).
			for (double off : { -0.4, -0.2, 0.0, 0.1, 0.18 })
				Assert::AreEqual(1000.0 / 2160, SourceResolution::SnapRatio(1000.0 / 2160 + off / 256, 2160, 256), 0.0, L"1000 of 2160");
			// The integration's case: 128-px tiles at 1080 read 540 lines as ~542; exactly 1/2 now.
			Assert::AreEqual(0.5, SourceResolution::SnapRatio(542.0 / 1080, 1080, 128), 0.0, L"542 of 1080 -> exactly 0.5000");
			Assert::AreEqual(std::string("~540 (0.50)"), SourceResolution::Describe(SourceResolution::SnapRatio(542.0 / 1080, 1080, 128), 1080));
			// Unchanged: native, no frame, no tile.
			Assert::AreEqual(1.0, SourceResolution::SnapRatio(1.0, 2160, 256), 0.0);
			Assert::AreEqual(0.5013, SourceResolution::SnapRatio(0.5013, 0, 256), 0.0);
			Assert::AreEqual(0.5013, SourceResolution::SnapRatio(0.5013, 2160, 0), 0.0);
			// Always an even size below the frame.
			for (int frame : { 480, 720, 1080, 1440, 2160, 1920, 3840 })
				for (int tile : { 128, 256 })
					for (double r = 0.25; r < 0.95; r += 0.0037)
					{
						const double snapped = SourceResolution::SnapRatio(r, frame, tile);
						const double lines = snapped * frame;
						Assert::AreEqual(0.0, lines - std::round(lines), 1e-9, L"a whole number of lines");
						Assert::AreEqual(0, static_cast<int>(std::lround(lines)) % 2, L"an even number");
						Assert::IsTrue(std::fabs(snapped - r) <= SourceResolution::kSnapBins / tile + 1e-12 || std::fabs(snapped - r) <= 1.0 / frame + 1e-12, L"within the snap reach");
					}
		}

		// W21-5: every codeMaximum-scaled law in SourceResolutionDetector scales honestly from 10-bit (1023)
		// to 12-bit (4095): bar flat tolerance (2 / codeMaximum), Informative quantisation floor
		// (log10(step^2 / 12)), ReadFrame noiseLevel (flatSpreadCodes / codeMaximum), ReadFrame
		// quantisationFloor, and signalBits = 12 effective-bit snapping. Every assertion is paired with an
		// in-test negative control on the exact same synthetic tiles at codeMaximum = 1023 (and codingFixes off).
		TEST_METHOD(TwelveBitCodeMaximumScalesQuantisationFloorAndBarTolerance)
		{
			auto hashDelta12 = [](int x, int y) -> int {
				// Deterministic aperiodic 2D hash -> uniform integer in [-5, +5] 12-bit codes.
				// Variance = ((11^2 - 1) / 12) / 4095^2 = 10 / 4095^2 ~= 5.963e-7 (log10 ~= -6.2245),
				// sitting +0.58 decades above the 12-bit Informative threshold (-6.804)
				// and -0.63 decades below the 10-bit Informative threshold (-5.599).
				uint64_t h = (static_cast<uint64_t>(static_cast<uint32_t>(x)) * 0x9E3779B97F4A7C15ULL) ^
					(static_cast<uint64_t>(static_cast<uint32_t>(y)) * 0xBF58476D1CE4E5B9ULL) ^
					0x94D049BB133111EBULL;
				h ^= h >> 30;
				h *= 0xBF58476D1CE4E5B9ULL;
				h ^= h >> 27;
				h *= 0x94D049BB133111EBULL;
				h ^= h >> 31;
				return static_cast<int>(h % 11ULL) - 5;
			};

			// 1. Informative(), ReadFrame::noiseLevel, and ReadFrame::quantisationFloor on the exact same
			//    low-amplitude 12-bit tile at codeMaximum = 4095 vs negative control codeMaximum = 1023.
			std::vector<float> lowAmpTile(static_cast<size_t>(kTile) * kTile);
			for (int y = 0; y < kTile; ++y)
				for (int x = 0; x < kTile; ++x)
					lowAmpTile[static_cast<size_t>(y) * kTile + static_cast<size_t>(x)] =
						static_cast<float>(2048 + hashDelta12(x, y)) / 4095.0f;

			SourceResolution::Spectrum specLow;
			Assert::IsTrue(SourceResolution::Analyse(lowAmpTile.data(), kTile, kTile, specLow, 4095),
				L"Analyse succeeds on synthetic 12-bit tile");

			SourceResolution::Thresholds t12;
			t12.codeMaximum = 4095;
			SourceResolution::Thresholds t10;
			t10.codeMaximum = 1023;

			Assert::IsTrue(SourceResolution::Informative(specLow, t12),
				L"12-bit low-amplitude texture stands above the 12-bit quantisation floor + informativeDecades");
			Assert::IsFalse(SourceResolution::Informative(specLow, t10),
				L"negative control: exact same tile fails Informative under hardcoded 10-bit codeMaximum = 1023");

			const SourceResolution::FrameReading r12 = SourceResolution::ReadFrame({ specLow }, t12);
			const SourceResolution::FrameReading r10 = SourceResolution::ReadFrame({ specLow }, t10);

			Assert::IsTrue(r12.informative(), L"ReadFrame reports informative at codeMaximum = 4095");
			Assert::IsFalse(r10.informative(), L"negative control: ReadFrame reports uninformative at codeMaximum = 1023");

			const double expectedFloor12 = std::log10((1.0 / 4095.0) * (1.0 / 4095.0) / 12.0);
			const double expectedFloor10 = std::log10((1.0 / 1023.0) * (1.0 / 1023.0) / 12.0);
			const double expectedGap = 2.0 * std::log10(4095.0 / 1023.0);
			Assert::AreEqual(expectedFloor12, r12.quantisationFloor, 1e-12, L"12-bit quantisationFloor = log10((1/4095)^2 / 12)");
			Assert::AreEqual(expectedFloor10, r10.quantisationFloor, 1e-12, L"10-bit negative control quantisationFloor = log10((1/1023)^2 / 12)");
			Assert::AreEqual(expectedGap, r10.quantisationFloor - r12.quantisationFloor, 1e-12,
				L"10-bit vs 12-bit quantisationFloor differs by 2 * log10(4095 / 1023) ~= 1.2047 decades");

			Assert::AreEqual(2.0 / 4095.0, r12.noiseLevel, 1e-12, L"12-bit noiseLevel = flatSpreadCodes / 4095");
			Assert::AreEqual(2.0 / 1023.0, r10.noiseLevel, 1e-12, L"10-bit negative control noiseLevel = flatSpreadCodes / 1023");
			Assert::AreEqual(4095.0 / 1023.0, r10.noiseLevel / r12.noiseLevel, 1e-9,
				L"10-bit noiseLevel is ~4x larger than 12-bit noiseLevel");

			// 2. signalBits = 12 effective-bit snapping: a 12-bit ramp populating 13/16 codes per 16-code window
			//    yields effectiveBits = 12 + log2(13/16) ~= 11.70 (>= 12 - 0.5), which snaps to 12 bits when
			//    codingFixes is on; a 10-bit-in-12-bit ramp (4/16 codes) yields 10.0 bits (< 11.5) and stays at 10.
			std::vector<float> rampSnap12(static_cast<size_t>(kTile) * kTile);
			std::vector<float> rampTenInTwelve(static_cast<size_t>(kTile) * kTile);
			for (int y = 0; y < kTile; ++y)
				for (int x = 0; x < kTile; ++x)
				{
					const int codeNear12 = 1024 + (x / 13) * 16 + (x % 13);
					const int code10In12 = 1024 + (x % 64) * 4;
					rampSnap12[static_cast<size_t>(y) * kTile + static_cast<size_t>(x)] = static_cast<float>(codeNear12) / 4095.0f;
					rampTenInTwelve[static_cast<size_t>(y) * kTile + static_cast<size_t>(x)] = static_cast<float>(code10In12) / 4095.0f;
				}

			SourceResolution::Spectrum specSnap12, spec10In12;
			Assert::IsTrue(SourceResolution::Analyse(rampSnap12.data(), kTile, kTile, specSnap12, 4095));
			specSnap12.coding = VpUnit::CodingEvidence::MeasureTile(rampSnap12.data(), kTile, kTile, 4095);
			Assert::IsTrue(SourceResolution::Analyse(rampTenInTwelve.data(), kTile, kTile, spec10In12, 4095));
			spec10In12.coding = VpUnit::CodingEvidence::MeasureTile(rampTenInTwelve.data(), kTile, kTile, 4095);

			const SourceResolution::FrameReading rSnap12 = SourceResolution::ReadFrame({ specSnap12 }, t12);
			Assert::IsTrue(rSnap12.effectiveBits > 11.5 && rSnap12.effectiveBits < 11.9,
				L"13/16-occupied 12-bit ramp produces effectiveBits strictly inside (11.5, 11.9)");
			Assert::AreEqual(expectedFloor12, rSnap12.quantisationFloor, 1e-12,
				L"effectiveBits >= signalBits - 0.5 snaps to signalBits = 12 and yields the full 12-bit floor");

			SourceResolution::Thresholds t12NoSnap = t12;
			t12NoSnap.codingFixes = false;
			const SourceResolution::FrameReading rNoSnap12 = SourceResolution::ReadFrame({ specSnap12 }, t12NoSnap);
			Assert::IsTrue(rNoSnap12.quantisationFloor > expectedFloor12 + 0.1,
				L"negative control: without codingFixes snapping, ~11.7-bit effective depth leaves quantisationFloor elevated");

			const SourceResolution::FrameReading rTenInTwelve = SourceResolution::ReadFrame({ spec10In12 }, t12);
			const double expectedFloor10In12 = std::log10((4.0 / 4095.0) * (4.0 / 4095.0) / 12.0);
			Assert::IsTrue(rTenInTwelve.effectiveBits > 9.9 && rTenInTwelve.effectiveBits < 10.1,
				L"4/16-occupied 12-bit ramp reads as 10 effective bits");
			Assert::AreEqual(expectedFloor10In12, rTenInTwelve.quantisationFloor, 1e-9,
				L"negative control: 10-bit content in a 12-bit signal does NOT snap to 12 bits");

			const SourceResolution::FrameReading rSnap10 = SourceResolution::ReadFrame({ specSnap12 }, t10);
			Assert::AreEqual(expectedFloor10, rSnap10.quantisationFloor, 1e-12,
				L"negative control: exact same 12-bit spectrum clamped to codeMaximum = 1023 snaps to 10-bit floor");

			// 3. Bar flat tolerance (flat = 2 / codeMaximum): a dark left region with 3-code 12-bit ripple
			//    (3/4095 > 2/4095, but 3/4095 < 2/1023 ~= 8/4095) must NOT be flagged as a bar at 12-bit,
			//    while the exact same tile IS falsely flagged as a bar at 10-bit; a 1-code 12-bit bar still is.
			std::vector<float> barRipple3(static_cast<size_t>(kTile) * kTile, 0.5f);
			std::vector<float> barRipple1(static_cast<size_t>(kTile) * kTile, 0.5f);
			for (int y = 0; y < kTile; ++y)
				for (int x = 0; x < 32; ++x)
				{
					barRipple3[static_cast<size_t>(y) * kTile + static_cast<size_t>(x)] =
						static_cast<float>((y & 1) ? 83 : 80) / 4095.0f;
					barRipple1[static_cast<size_t>(y) * kTile + static_cast<size_t>(x)] =
						static_cast<float>((y & 1) ? 81 : 80) / 4095.0f;
				}

			SourceResolution::Spectrum bar12, bar10, trueBar12;
			Assert::IsTrue(SourceResolution::Analyse(barRipple3.data(), kTile, kTile, bar12, 4095));
			Assert::IsTrue(SourceResolution::Analyse(barRipple3.data(), kTile, kTile, bar10, 1023));
			Assert::IsTrue(SourceResolution::Analyse(barRipple1.data(), kTile, kTile, trueBar12, 4095));

			Assert::AreEqual(0, bar12.barLeft,
				L"3-code 12-bit dark ripple (3/4095 > 2/4095) is NOT falsely flagged as a constant bar at codeMaximum = 4095");
			Assert::AreEqual(32, bar10.barLeft,
				L"negative control: exact same 3-code 12-bit ripple IS falsely flagged as a 32-px bar at codeMaximum = 1023");
			Assert::AreEqual(32, trueBar12.barLeft,
				L"true 1-code 12-bit dark bar (1/4095 <= 2/4095) is still detected at codeMaximum = 4095");
		}

		// W21-5: Monitor::AheadWorker must propagate the look-ahead's codeMaximum (e.g. 4095 for 12-bit) into
		// ReadFrame's Thresholds::codeMaximum. Pre-fix SourceResolutionMonitor.cpp left thresholds.codeMaximum at
		// default 1023, causing low-amplitude 12-bit frames sitting between the 12-bit and 10-bit quantisation
		// floors to report Ahead().informative == false.
		TEST_METHOD(LookAheadWorkerPropagatesTwelveBitCodeMaximumToReadFrame)
		{
			constexpr int kWidth = 1920;
			constexpr int kHeight = 1080;

			auto lumaNorm = [](int x, int y) -> double {
				// Exact same 12-bit low-amplitude mid-grey texture: variance = 10 / 4095^2 (log10 ~= -6.2245),
				// strictly above the 12-bit Informative threshold (-6.804) and strictly below the 10-bit
				// Informative threshold (-5.599) even after 10-bit integer rounding (~ -6.13).
				uint64_t h = (static_cast<uint64_t>(static_cast<uint32_t>(x)) * 0x9E3779B97F4A7C15ULL) ^
					(static_cast<uint64_t>(static_cast<uint32_t>(y)) * 0xBF58476D1CE4E5B9ULL) ^
					0x94D049BB133111EBULL;
				h ^= h >> 30;
				h *= 0xBF58476D1CE4E5B9ULL;
				h ^= h >> 27;
				h *= 0x94D049BB133111EBULL;
				h ^= h >> 31;
				const int delta = static_cast<int>(h % 11ULL) - 5;
				return static_cast<double>(2048 + delta) / 4095.0;
			};

			auto runLookAhead = [&](uint32_t codeMax) -> SourceResolutionMonitor::Monitor::AheadState {
				// Stack-allocated Monitor: ~Monitor() cleanly stops and joins both worker threads via RAII.
				SourceResolutionMonitor::Monitor monitor;

				SourceResolutionMonitor::Snapshot snap;
				snap.reading = true;
				snap.declaredRatio = 0.5;
				snap.confidence = 1.0;
				snap.nativeWidth = kWidth;
				snap.nativeHeight = kHeight;
				snap.frames = 1;
				monitor.InjectResultForTest(snap, 1);

				std::string why;
				const double factor = monitor.AutoFactor(kHeight, 0.5, why, 1.0, 1);
				Assert::AreEqual(1.0, factor, 1e-9, L"AutoFactor enters pending engage while holding native");

				SourceResolutionMonitor::CodedLumaSampler blackSampler;
				blackSampler.codeMaximum = codeMax;
				blackSampler.read = [](int, int) { return 0; };
				monitor.LookAheadFrame(10, kWidth, kHeight, blackSampler, 0, 0, kWidth, kHeight);

				SourceResolutionMonitor::CodedLumaSampler textureSampler;
				textureSampler.codeMaximum = codeMax;
				textureSampler.read = [lumaNorm, codeMax](int x, int y) {
					return static_cast<int>(std::lround(lumaNorm(x, y) * static_cast<double>(codeMax)));
				};
				monitor.LookAheadFrame(11, kWidth, kHeight, textureSampler, 0, 0, kWidth, kHeight);

				SourceResolutionMonitor::Monitor::AheadState state;
				for (int waitMs = 0; waitMs < 5000; ++waitMs)
				{
					state = monitor.Ahead();
					if (state.ready && state.targetSequence == 11) break;
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				return state;
			};

			const SourceResolutionMonitor::Monitor::AheadState ahead12 = runLookAhead(4095u);
			Assert::IsTrue(ahead12.ready && ahead12.targetSequence == 11,
				L"AheadWorker completed analysis of target frame 11 at codeMaximum = 4095");
			Assert::IsTrue(ahead12.informative,
				L"12-bit LookAheadFrame must propagate codeMaximum = 4095 into ReadFrame thresholds so Ahead().informative is true");

			// Mandatory in-test negative control: exact same normalised luma values fed at codeMaximum = 1023.
			const SourceResolutionMonitor::Monitor::AheadState ahead10 = runLookAhead(1023u);
			Assert::IsTrue(ahead10.ready && ahead10.targetSequence == 11,
				L"AheadWorker completed analysis of target frame 11 at negative-control codeMaximum = 1023");
			Assert::IsFalse(ahead10.informative,
				L"negative control: exact same luma values at codeMaximum = 1023 sit below the 10-bit floor and read uninformative");
		}

		// O#8 (X6 -> U8 PictureRect): SourceResolution::Analyse delegates tile-bar margin detection to
		// VpUnit::PictureRect::DetectTileBars (preserving W21-5 codeMaximum scaling, dark ceiling, padded stride,
		// all-black empty active rect, degenerate/NaN guards, and kUnitVersion == 1), paired with same-input
		// negative controls proving every guard is real.
		TEST_METHOD(TileBarDetectionUsesSharedU8PictureRectWithBitDepthAndEdgeGuards)
		{
			Assert::AreEqual(uint32_t(1), VpUnit::PictureRect::kUnitVersion,
				L"U8 PictureRect::kUnitVersion remains pinned at 1");

			auto texturedPixel = [](int x, int y) -> float {
				// Deterministic non-constant mid-luma texture in [0.35, 0.65], well above darkCeiling = 0.1.
				return 0.35f + 0.30f * static_cast<float>((x * 7 + y * 13) % 17) / 16.0f;
			};

			auto makeTileWithBars = [&](int barL, int barR, int barT, int barB, int stride, float barVal) {
				std::vector<float> buf(static_cast<size_t>(kTile) * static_cast<size_t>(stride), 0.95f); // bright sentinel in stride padding
				for (int y = 0; y < kTile; ++y)
				{
					const bool inBarY = (y < barT) || (y >= kTile - barB);
					for (int x = 0; x < kTile; ++x)
					{
						const bool inBarX = (x < barL) || (x >= kTile - barR);
						buf[static_cast<size_t>(y) * static_cast<size_t>(stride) + static_cast<size_t>(x)] =
							(inBarX || inBarY) ? barVal : texturedPixel(x, y);
					}
				}
				return buf;
			};

			const float kStudioBlack10 = 64.0f / 1023.0f; // ~= 0.06256 <= darkCeiling (0.1)

			// 1. Letterbox (top + bottom dark bars), pillarbox (left + right dark bars),
			//    and asymmetric 4-sided dark bars (exercising non-tight padded stride with bright sentinels).
			struct BarCase { int l, r, t, b, stride; const wchar_t* label; };
			const BarCase cases[] = {
				{ 0,  0,  24, 40, kTile,      L"letterbox" },
				{ 36, 20, 0,  0,  kTile,      L"pillarbox" },
				{ 18, 30, 12, 44, kTile + 17, L"asymmetric 4-sided with padded stride" },
			};
			for (const BarCase& c : cases)
			{
				const std::vector<float> tile = makeTileWithBars(c.l, c.r, c.t, c.b, c.stride, kStudioBlack10);
				const VpUnit::PictureRect::TileBars bars =
					VpUnit::PictureRect::DetectTileBars(tile.data(), c.stride, kTile, 1023);
				SourceResolution::Spectrum spec;
				Assert::IsTrue(SourceResolution::Analyse(tile.data(), c.stride, kTile, spec, 1023), c.label);

				Assert::AreEqual(c.l, bars.left, c.label);
				Assert::AreEqual(c.r, bars.right, c.label);
				Assert::AreEqual(c.t, bars.top, c.label);
				Assert::AreEqual(c.b, bars.bottom, c.label);
				Assert::AreEqual(bars.left, spec.barLeft, L"Analyse barLeft matches U8 DetectTileBars");
				Assert::AreEqual(bars.right, spec.barRight, L"Analyse barRight matches U8 DetectTileBars");
				Assert::AreEqual(bars.top, spec.barTop, L"Analyse barTop matches U8 DetectTileBars");
				Assert::AreEqual(bars.bottom, spec.barBottom, L"Analyse barBottom matches U8 DetectTileBars");

				const VpUnit::PictureRect::Rect active = VpUnit::PictureRect::TileActiveRect(kTile, bars);
				Assert::IsFalse(active.Empty(), c.label);
				Assert::AreEqual(static_cast<float>(c.l), active.x0, 0.0f, c.label);
				Assert::AreEqual(static_cast<float>(c.t), active.y0, 0.0f, c.label);
				Assert::AreEqual(static_cast<float>(kTile - c.r), active.x1, 0.0f, c.label);
				Assert::AreEqual(static_cast<float>(kTile - c.b), active.y1, 0.0f, c.label);
				Assert::IsTrue(VpUnit::PictureRect::InPicture(active, active.x0, active.y0), L"active top-left inclusive");
				Assert::IsFalse(VpUnit::PictureRect::InPicture(active, active.x1, active.y0), L"active right exclusive");
				Assert::IsFalse(VpUnit::PictureRect::InPicture(active, active.x0, active.y1), L"active bottom exclusive");
			}

			// 2. All-black tile: barLeft == kTile, barRight == 0, barTop == kTile, barBottom == 0, TileActiveRect is Empty().
			{
				const std::vector<float> allBlack(static_cast<size_t>(kTile) * kTile, kStudioBlack10);
				const VpUnit::PictureRect::TileBars bars =
					VpUnit::PictureRect::DetectTileBars(allBlack.data(), kTile, kTile, 1023);
				SourceResolution::Spectrum spec;
				Assert::IsTrue(SourceResolution::Analyse(allBlack.data(), kTile, kTile, spec, 1023));

				Assert::AreEqual(kTile, bars.left, L"all-black tile left == kTile");
				Assert::AreEqual(0, bars.right, L"all-black tile right == 0");
				Assert::AreEqual(kTile, bars.top, L"all-black tile top == kTile");
				Assert::AreEqual(0, bars.bottom, L"all-black tile bottom == 0");
				Assert::AreEqual(bars.left, spec.barLeft);
				Assert::AreEqual(bars.right, spec.barRight);
				Assert::AreEqual(bars.top, spec.barTop);
				Assert::AreEqual(bars.bottom, spec.barBottom);
				Assert::IsTrue(VpUnit::PictureRect::TileActiveRect(kTile, bars).Empty(),
					L"all-black tile active rect must be Empty()");

				// 3. Invalid / degenerate inputs to DetectTileBars & TileActiveRect.
				const VpUnit::PictureRect::TileBars bNull = VpUnit::PictureRect::DetectTileBars(nullptr, kTile, kTile, 1023);
				const VpUnit::PictureRect::TileBars bZero = VpUnit::PictureRect::DetectTileBars(allBlack.data(), kTile, 0, 1023);
				const VpUnit::PictureRect::TileBars bNeg = VpUnit::PictureRect::DetectTileBars(allBlack.data(), kTile, -4, 1023);
				const VpUnit::PictureRect::TileBars bShortStride = VpUnit::PictureRect::DetectTileBars(allBlack.data(), kTile - 1, kTile, 1023);
				const VpUnit::PictureRect::TileBars invalidCases[] = { bNull, bZero, bNeg, bShortStride };
				for (const VpUnit::PictureRect::TileBars& b : invalidCases)
				{
					Assert::AreEqual(0, b.left, L"invalid input returns zero left bar");
					Assert::AreEqual(0, b.right, L"invalid input returns zero right bar");
					Assert::AreEqual(0, b.top, L"invalid input returns zero top bar");
					Assert::AreEqual(0, b.bottom, L"invalid input returns zero bottom bar");
				}
				Assert::IsTrue(VpUnit::PictureRect::TileActiveRect(0, bars).Empty(), L"n <= 0 yields Empty()");
				VpUnit::PictureRect::TileBars negMargin;
				negMargin.left = -1;
				Assert::IsTrue(VpUnit::PictureRect::TileActiveRect(kTile, negMargin).Empty(), L"negative margin yields Empty()");
				VpUnit::PictureRect::TileBars fullSpan;
				fullSpan.left = kTile / 2;
				fullSpan.right = kTile / 2;
				Assert::IsTrue(VpUnit::PictureRect::TileActiveRect(kTile, fullSpan).Empty(), L"left + right == n yields Empty()");
			}

			// 4. NaN pixel inside an otherwise dark bar column/row must reject that column/row as non-bar.
			{
				std::vector<float> nanColTile = makeTileWithBars(32, 0, 0, 0, kTile, kStudioBlack10);
				Assert::AreEqual(32, VpUnit::PictureRect::DetectTileBars(nanColTile.data(), kTile, kTile, 1023).left,
					L"precondition: clean 32-px dark left bar");
				nanColTile[static_cast<size_t>(123) * kTile + static_cast<size_t>(10)] = std::numeric_limits<float>::quiet_NaN();

				// Mandatory same-input negative control: naive std::min/std::max scan without NaN rejection
				// (exact pre-fix X6 pattern) silently ignores NaN and falsely flags all 32 columns as a bar.
				const double maxSpan10 = 2.0 / 1023.0;
				const double darkCeil = 0.1;
				int naiveLeft = 0;
				while (naiveLeft < kTile)
				{
					double lo = 1e9, hi = -1e9;
					for (int y = 0; y < kTile; ++y)
					{
						const double v = nanColTile[static_cast<size_t>(y) * kTile + static_cast<size_t>(naiveLeft)];
						lo = (std::min)(lo, v);
						hi = (std::max)(hi, v);
					}
					if (!(hi - lo <= maxSpan10 && hi <= darkCeil)) break;
					++naiveLeft;
				}
				Assert::AreEqual(32, naiveLeft,
					L"negative control: naive min/max scan without NaN check silently ignores NaN and returns 32");

				const VpUnit::PictureRect::TileBars nanBars =
					VpUnit::PictureRect::DetectTileBars(nanColTile.data(), kTile, kTile, 1023);
				SourceResolution::Spectrum nanSpec;
				Assert::IsTrue(SourceResolution::Analyse(nanColTile.data(), kTile, kTile, nanSpec, 1023));
				Assert::AreEqual(10, nanBars.left, L"NaN pixel at column 10 rejects column 10 as non-bar");
				Assert::AreEqual(10, nanSpec.barLeft, L"Analyse inherits U8 NaN column rejection");

				// NaN at row 0 of column 0 exercises the initial lo != lo guard.
				nanColTile[0] = std::numeric_limits<float>::quiet_NaN();
				const VpUnit::PictureRect::TileBars nanOrigin =
					VpUnit::PictureRect::DetectTileBars(nanColTile.data(), kTile, kTile, 1023);
				Assert::AreEqual(0, nanOrigin.left, L"NaN at (0, 0) rejects column 0");
				Assert::AreEqual(0, nanOrigin.top, L"NaN at (0, 0) rejects row 0");

				// NaN inside a dark top bar row rejects that row.
				std::vector<float> nanRowTile = makeTileWithBars(0, 0, 24, 0, kTile, kStudioBlack10);
				nanRowTile[static_cast<size_t>(7) * kTile + static_cast<size_t>(50)] = std::numeric_limits<float>::quiet_NaN();
				Assert::AreEqual(7, VpUnit::PictureRect::DetectTileBars(nanRowTile.data(), kTile, kTile, 1023).top,
					L"NaN pixel at row 7 rejects row 7 as non-bar");
			}

			// 5. Mandatory same-input negative control #1: 12-bit 3-code dark ripple (80/4095 & 83/4095;
			//    span = 3/4095 > 2/4095 at 12-bit, but < 2/1023 at 10-bit) vs 1-code 12-bit dark bar.
			{
				std::vector<float> ripple3 = makeTileWithBars(0, 0, 0, 0, kTile, kStudioBlack10);
				std::vector<float> ripple1 = makeTileWithBars(0, 0, 0, 0, kTile, kStudioBlack10);
				for (int y = 0; y < kTile; ++y)
				{
					for (int x = 0; x < 32; ++x)
					{
						ripple3[static_cast<size_t>(y) * kTile + static_cast<size_t>(x)] =
							static_cast<float>((y & 1) ? 83 : 80) / 4095.0f;
						ripple1[static_cast<size_t>(y) * kTile + static_cast<size_t>(x)] =
							static_cast<float>((y & 1) ? 81 : 80) / 4095.0f;
					}
				}

				const VpUnit::PictureRect::TileBars bars12 =
					VpUnit::PictureRect::DetectTileBars(ripple3.data(), kTile, kTile, 4095);
				const VpUnit::PictureRect::TileBars bars10 =
					VpUnit::PictureRect::DetectTileBars(ripple3.data(), kTile, kTile, 1023);
				const VpUnit::PictureRect::TileBars trueBar12 =
					VpUnit::PictureRect::DetectTileBars(ripple1.data(), kTile, kTile, 4095);

				SourceResolution::Spectrum spec12, spec10, specTrue12;
				Assert::IsTrue(SourceResolution::Analyse(ripple3.data(), kTile, kTile, spec12, 4095));
				Assert::IsTrue(SourceResolution::Analyse(ripple3.data(), kTile, kTile, spec10, 1023));
				Assert::IsTrue(SourceResolution::Analyse(ripple1.data(), kTile, kTile, specTrue12, 4095));

				Assert::AreEqual(0, bars12.left,
					L"12-bit 3-code dark ripple (3/4095 > 2/4095) is NOT flagged as bar at codeMaximum = 4095");
				Assert::AreEqual(0, spec12.barLeft,
					L"Analyse at codeMaximum = 4095 rejects 3-code 12-bit dark ripple");
				Assert::AreEqual(32, bars10.left,
					L"negative control: exact same 3-code 12-bit buffer IS flagged as 32-px bar at codeMaximum = 1023");
				Assert::AreEqual(32, spec10.barLeft,
					L"negative control: Analyse at codeMaximum = 1023 flags exact same 3-code buffer as 32-px bar");
				Assert::AreEqual(32, trueBar12.left,
					L"1-code 12-bit dark bar (1/4095 <= 2/4095) IS detected as 32-px bar at codeMaximum = 4095");
				Assert::AreEqual(32, specTrue12.barLeft,
					L"Analyse at codeMaximum = 4095 detects 1-code 12-bit dark bar");
			}

			// 6. Mandatory same-input negative control #2: bright flat border (constant 0.50f > darkCeiling = 0.1).
			{
				const std::vector<float> brightFlat = makeTileWithBars(32, 0, 0, 0, kTile, 0.50f);

				// Prove directly on the exact same columns that a naive flatness-only check falsely flags all 32 columns.
				const double maxSpan10 = 2.0 / 1023.0;
				int naiveFlatOnlyCols = 0;
				while (naiveFlatOnlyCols < kTile)
				{
					double lo = static_cast<double>(brightFlat[static_cast<size_t>(naiveFlatOnlyCols)]);
					double hi = lo;
					for (int y = 1; y < kTile; ++y)
					{
						const double v = static_cast<double>(brightFlat[static_cast<size_t>(y) * kTile + static_cast<size_t>(naiveFlatOnlyCols)]);
						lo = (std::min)(lo, v);
						hi = (std::max)(hi, v);
					}
					if (!((hi - lo) <= maxSpan10)) break;
					++naiveFlatOnlyCols;
				}
				Assert::AreEqual(32, naiveFlatOnlyCols,
					L"negative control: naive flatness-only check (ignoring darkCeiling) falsely flags all 32 bright-flat columns");

				const VpUnit::PictureRect::TileBars brightBars =
					VpUnit::PictureRect::DetectTileBars(brightFlat.data(), kTile, kTile, 1023);
				SourceResolution::Spectrum brightSpec;
				Assert::IsTrue(SourceResolution::Analyse(brightFlat.data(), kTile, kTile, brightSpec, 1023));
				Assert::AreEqual(0, brightBars.left,
					L"bright flat 0.50f border (> darkCeiling 0.1) must NOT be flagged by U8 DetectTileBars");
				Assert::AreEqual(0, brightSpec.barLeft,
					L"bright flat 0.50f border (> darkCeiling 0.1) must NOT be flagged by SourceResolution::Analyse");
			}
		}
	};
}
