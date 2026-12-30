// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "SourceResolutionDetector.h"
#include <VP-V/core/OnePole.h>
#include <VP-V/core/lib/GeneralRateLog.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <climits>
#include <cstdint>
#include <limits>
#include <mutex>
#include <cstdio>
#include <cassert>
#include <utility>
#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/identity/chain/HdrNoiseFloor.h>
#include <VP-V/modules/input/source_analysis/identity/chain/SidGates.h>
#include <VP-V/modules/input/source_analysis/picture/shared/PictureRect.h>

namespace SourceResolution
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;

		bool PowerOfTwo(int n) { return n >= 64 && n <= 1024 && (n & (n - 1)) == 0; }

		int PlanIndex(int n)
		{
			switch (n)
			{
			case 64: return 0;
			case 128: return 1;
			case 256: return 2;
			case 512: return 3;
			case 1024: return 4;
			default: return -1;
			}
		}

		// Precomputed FFT plan, Hann window, window autocorrelation, and cosine table per
		// valid tile size (64..1024). Values follow the exact IEEE-754 evaluation order of
		// the uncached loops so Analyse() stays bit-identical while avoiding per-tile setup.
		struct FftTilePlan
		{
			int n = 0;
			int maxLag = 0;
			double windowEnergy = 0.0;
			std::vector<double> window;
			std::vector<double> windowAuto;
			std::vector<std::pair<uint16_t, uint16_t>> bitrevPairs;
			std::vector<std::vector<std::complex<double>>> stageTwiddles;
			std::vector<double> cosTable;
		};

		struct TileScratch
		{
			std::vector<int> rows;
			std::vector<int> columns;
			std::vector<std::complex<double>> line;
			std::vector<std::complex<double>> lines;
			std::vector<double> r;
			std::vector<double> v;
		};

		TileScratch& GetTileScratch()
		{
			thread_local TileScratch scratch;
			return scratch;
		}

		void BuildFftTilePlan(FftTilePlan& plan, int n)
		{
			plan.n = n;
			plan.maxLag = n / 4;
			plan.window.resize(static_cast<size_t>(n));
			double energy = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * (i + 0.5) / n);
				plan.window[static_cast<size_t>(i)] = w;
				energy += w * w;
			}
			plan.windowEnergy = energy;

			plan.windowAuto.assign(static_cast<size_t>(plan.maxLag) + 2, 0.0);
			for (int lag = 0; lag <= plan.maxLag + 1; ++lag)
			{
				double s = 0.0;
				for (int i = 0; i + lag < n; ++i)
					s += plan.window[static_cast<size_t>(i)] * plan.window[static_cast<size_t>(i + lag)];
				plan.windowAuto[static_cast<size_t>(lag)] = s / plan.windowEnergy;
			}

			const size_t sz = static_cast<size_t>(n);
			for (size_t i = 1, j = 0; i < sz; ++i)
			{
				size_t bit = sz >> 1;
				for (; j & bit; bit >>= 1) j ^= bit;
				j ^= bit;
				if (i < j) plan.bitrevPairs.emplace_back(static_cast<uint16_t>(i), static_cast<uint16_t>(j));
			}
			for (size_t len = 2; len <= sz; len <<= 1)
			{
				const double angle = -2.0 * kPi / static_cast<double>(len);
				const std::complex<double> wl(std::cos(angle), std::sin(angle));
				std::vector<std::complex<double>> tw(len / 2);
				std::complex<double> w(1.0, 0.0);
				for (size_t k = 0; k < len / 2; ++k)
				{
					tw[k] = w;
					w *= wl;
				}
				plan.stageTwiddles.push_back(std::move(tw));
			}

			const int bins = n / 2 + 1;
			plan.cosTable.assign(static_cast<size_t>(plan.maxLag + 2) * static_cast<size_t>(bins), 0.0);
			for (int lag = 0; lag <= plan.maxLag + 1; ++lag)
			{
				double* row = plan.cosTable.data() + static_cast<size_t>(lag) * static_cast<size_t>(bins);
				for (int k = 1; k <= n / 2; ++k)
					row[k] = std::cos(2.0 * kPi * k * lag / n);
			}
		}

		const FftTilePlan& GetFftTilePlan(int n)
		{
			static FftTilePlan plans[5];
			static std::once_flag flags[5];
			const int idx = PlanIndex(n);
			assert(idx >= 0 && idx < 5);
			std::call_once(flags[idx], [idx, n]() { BuildFftTilePlan(plans[idx], n); });
			return plans[idx];
		}

		// In-place iterative radix-2 FFT using precomputed bit-reversal pairs and stage twiddles.
		void Fft(std::vector<std::complex<double>>& a, const FftTilePlan& plan)
		{
			const size_t n = static_cast<size_t>(plan.n);
			for (const std::pair<uint16_t, uint16_t>& p : plan.bitrevPairs)
				std::swap(a[p.first], a[p.second]);
			size_t stage = 0;
			for (size_t len = 2; len <= n; len <<= 1, ++stage)
			{
				const size_t half = len / 2;
				const std::complex<double>* tw = plan.stageTwiddles[stage].data();
				for (size_t i = 0; i < n; i += len)
				{
					for (size_t k = 0; k < half; ++k)
					{
						const std::complex<double> u = a[i + k], v = a[i + k + half] * tw[k];
						a[i + k] = u + v;
						a[i + k + half] = u - v;
					}
				}
			}
		}

		// Bins at multiples of 1/8 and 1/16 cycles per pixel carry block-coding
		// edges (8x8 / 16x16 transforms), not picture detail: left out.
		bool BlockHarmonic(int bin, int n)
		{
			const int period = n / 16;
			if (period < 2) return false;
			const int r = bin % period;
			return r == 0 || r == 1 || r == period - 1;
		}
	}

	namespace
	{
		// Overlay text: sharp steps across (|a - b| >= a third of the range) counted per row;
		// the share of them in the densest band of n / 4 rows. Text drawn at the output
		// resolution (white strokes, dark edges) is a band of many such steps; an upscale
		// spreads every edge over two or more pixels and natural detail rarely concentrates.
		// Planner Q6 (2026-10-16): either axis - a band of rows (subtitles, lower thirds, anywhere
		// in the tile) or of columns (vertical CJK text, side captions); for the columns the
		// steps down are counted.
		// `lines` (optional): the separate bands of sharp steps along the axis that gave the share
		// (text lines; mixed-screen guard: subtitles are one or two, UI panels three or more).
		double TextBand(const float* luma, int stride, int n, TileScratch& scratch, int* lines = nullptr, double* sharpAcross = nullptr, double* sharpDown = nullptr)
		{
			scratch.rows.assign(static_cast<size_t>(n), 0);
			scratch.columns.assign(static_cast<size_t>(n), 0);
			std::vector<int>& rows = scratch.rows;
			std::vector<int>& columns = scratch.columns;
			long acrossTotal = 0, downTotal = 0;
			for (int y = 0; y < n; ++y)
			{
				const float* row = luma + static_cast<size_t>(y) * stride;
				const float* above = y > 0 ? row - stride : nullptr;
				int count = 0;
				for (int x = 0; x < n; ++x)
				{
					if (x > 0 && std::fabs(row[x] - row[x - 1]) >= 1.0f / 3.0f) ++count;
					if (above && std::fabs(row[x] - above[x]) >= 1.0f / 3.0f) { ++columns[static_cast<size_t>(x)]; ++downTotal; }
				}
				rows[static_cast<size_t>(y)] = count;
				acrossTotal += count;
			}
			const int band = n / 4;
			auto densest = [band, n](const std::vector<int>& lines, long total) {
				if (total < static_cast<long>(n) * n / 500) return 0.0;   // under 0.2 %: nothing to judge
				long sum = 0, best = 0;
				for (int i = 0; i < n; ++i)
				{
					sum += lines[static_cast<size_t>(i)];
					if (i >= band) sum -= lines[static_cast<size_t>(i - band)];
					best = (std::max)(best, sum);
				}
				return static_cast<double>(best) / total;
			};
			// Text lines: runs of lines (rows or columns) holding at least two sharp steps, gaps of up
			// to 3 bridged, at least 6 long and holding a fiftieth of the steps (stray steps in the
			// picture under the text are not a line).
			auto runs = [n](const std::vector<int>& counts, long total) {
				if (total < static_cast<long>(n) * n / 500) return 0;
				int found = 0, start = -1, last = -1;
				long sum = 0;
				auto close = [&]() {
					if (start >= 0 && last - start + 1 >= 6 && sum * 50 >= total) ++found;
					start = -1;
					sum = 0;
				};
				for (int i = 0; i < n; ++i)
				{
					if (counts[static_cast<size_t>(i)] < 2) continue;
					if (start >= 0 && i - last > 4) close();
					if (start < 0) start = i;
					last = i;
					sum += counts[static_cast<size_t>(i)];
				}
				close();
				return found;
			};
			if (sharpAcross) *sharpAcross = static_cast<double>(acrossTotal) / (static_cast<double>(n) * (n - 1));
			if (sharpDown) *sharpDown = static_cast<double>(downTotal) / (static_cast<double>(n) * (n - 1));
			const double acrossShare = densest(rows, acrossTotal), downShare = densest(columns, downTotal);
			if (lines) *lines = acrossShare >= downShare ? runs(rows, acrossTotal) : runs(columns, downTotal);
			return (std::max)(acrossShare, downShare);
		}
	}

	bool Analyse(const float* luma, int stride, int n, Spectrum& out, int codeMaximum)
	{
		if (!luma || !PowerOfTwo(n) || stride < n) return false;
		const FftTilePlan& plan = GetFftTilePlan(n);
		TileScratch& scratch = GetTileScratch();
		out.n = n;
		out.textBand = TextBand(luma, stride, n, scratch, &out.textLines, &out.sharpStepsH, &out.sharpStepsV);
		out.sharpSteps = 0.5 * (out.sharpStepsH + out.sharpStepsV);
		out.vertical.assign(n / 2 + 1, 0.0);
		out.horizontal.assign(n / 2 + 1, 0.0);
		const std::vector<double>& window = plan.window;
		const double windowEnergy = plan.windowEnergy;
		double total = 0.0;
		std::vector<std::complex<double>>& line = scratch.line;
		line.resize(static_cast<size_t>(n));
		const int bins = n / 2 + 1;
		std::vector<std::complex<double>>& lines = scratch.lines;
		lines.resize(static_cast<size_t>(n) * static_cast<size_t>(bins));
		// Columns (vertical frequencies) then rows (horizontal).
		for (int pass = 0; pass < 2; ++pass)
		{
			std::vector<double>& power = pass == 0 ? out.vertical : out.horizontal;
			std::vector<double>& mirror = pass == 0 ? out.mirrorVertical : out.mirrorHorizontal;
			for (int l = 0; l < n; ++l)
			{
				double mean = 0.0;
				for (int i = 0; i < n; ++i)
					mean += pass == 0 ? luma[static_cast<size_t>(i) * stride + l] : luma[static_cast<size_t>(l) * stride + i];
				mean /= n;
				if (pass == 0) total += mean;
				for (int i = 0; i < n; ++i)
				{
					const double v = pass == 0 ? luma[static_cast<size_t>(i) * stride + l] : luma[static_cast<size_t>(l) * stride + i];
					line[i] = std::complex<double>((v - mean) * window[i], 0.0);
				}
				Fft(line, plan);
				for (int k = 0; k <= n / 2; ++k)
				{
					power[k] += std::norm(line[k]) * (k == 0 || k == n / 2 ? 1.0 : 2.0);
					lines[static_cast<size_t>(l) * bins + k] = line[k];
				}
			}
			// White noise of variance v: sum over lines of |X|^2 = n * v * windowEnergy per bin
			// (one-sided doubling gives 2v); normalise to v per bin.
			for (double& p : power) p /= static_cast<double>(n) * windowEnergy * 2.0;

			// Mirror coherence. A picture resampled from samples at rate r (per
			// output pixel) has a spectrum periodic in r: its content at f and
			// at r - f are copies, Y(f) Y(r - f) = H(f) H(r - f) |X|^2 e^(i phi)
			// with one phase phi for every f and every line (it depends only on
			// where the source grid sits). Real detail at the two frequencies is
			// independent: random phases, coherence ~ 1 / sqrt(terms). For each
			// candidate r = m / n: |sum Y(k) Y(m - k)| / sum |Y(k) Y(m - k)| over
			// the lines and the bins just below r / 2 (bins within 2 of the
			// mirror point share the window's main lobe and are left out).
			mirror.assign(n, 0.0);
			for (int m = n / 8; m < n; ++m)
			{
				const int half = m / 2;
				const int band = (std::max)(4, static_cast<int>(std::lround(0.3 * half)));
				const int kFrom = (std::max)({ 2, half - band, m - n / 2 });
				const int kTo = (m - 5) / 2;   // m - k - k >= 5
				if (kTo - kFrom < 2) continue;
				// Latch precision (2026-10-17): on a 128-px tile the band is a few bins wide and the
				// harmonics with their neighbours are 3/8 of all bins, so some candidates kept no pair
				// at all (m = 42, 43 near 1/3: read 0, the peak taken at 44 - a 720-line source in 2160
				// read as 746, 360 in 1080 lost). Such a candidate leaves out the harmonics alone - below
				// the coding signatures (7/8, 15/16, 31/32 and the levels FindPeak reads around them keep
				// the full exclusion). On the 256-px tile (the thresholds' size) every candidate the
				// sweep and its checks read keeps three pairs: unchanged.
				int kept = 0;
				for (int k = kFrom; k <= kTo; ++k) if (!BlockHarmonic(k, n) && !BlockHarmonic(m - k, n)) ++kept;
				const bool exactOnly = kept < 3 && m < 7 * n / 8 - 2;
				const int period = n / 16;
				auto excluded = [&](int bin) { return exactOnly ? period >= 2 && bin % period == 0 : BlockHarmonic(bin, n); };
				std::complex<double> sum(0.0, 0.0);
				double magnitude = 0.0;
				for (int k = kFrom; k <= kTo; ++k)
				{
					if (excluded(k) || excluded(m - k)) continue;
					for (int l = 0; l < n; ++l)
					{
						const std::complex<double> product = lines[static_cast<size_t>(l) * bins + k] * lines[static_cast<size_t>(l) * bins + (m - k)];
						sum += product;
						magnitude += std::abs(product);
					}
				}
				mirror[m] = magnitude > 0.0 ? std::abs(sum) / magnitude : 0.0;
			}
		}
		// Planner Q5: exact periodicity from each axis's averaged power spectrum (Wiener-
		// Khinchin), divided by the window's own autocorrelation. A repeat counts only as a
		// local maximum standing at least 0.2 above the lowest value at a shorter lag: smooth
		// content decays without a return, periodic content dips and comes back.
		{
			const int maxLag = plan.maxLag;
			const std::vector<double>& windowAuto = plan.windowAuto;
			auto repeat = [&](const std::vector<double>& power) {
				std::vector<double>& r = scratch.r;
				r.assign(static_cast<size_t>(maxLag) + 2, 0.0);
				for (int lag = 0; lag <= maxLag + 1; ++lag)
				{
					const double* cosRow = plan.cosTable.data() + static_cast<size_t>(lag) * static_cast<size_t>(bins);
					double s = 0.0;
					for (int k = 1; k <= n / 2; ++k) s += power[static_cast<size_t>(k)] * cosRow[k];
					r[static_cast<size_t>(lag)] = s;
				}
				if (r[0] <= 0.0) return 0.0;
				std::vector<double>& v = scratch.v;
				v.assign(r.size(), 0.0);
				for (size_t lag = 0; lag < r.size(); ++lag)
					v[lag] = windowAuto[lag] > 0.05 ? r[lag] / r[0] / windowAuto[lag] : 0.0;
				double lowest = v[1], peak = 0.0;
				for (int lag = 2; lag <= maxLag; ++lag)
				{
					const double here = v[static_cast<size_t>(lag)];
					if (lag >= 3 && here >= v[static_cast<size_t>(lag - 1)] && here >= v[static_cast<size_t>(lag + 1)] && here - lowest >= 0.2)
						peak = (std::max)(peak, here);
					lowest = (std::min)(lowest, here);
				}
				return peak;
			};
			out.periodicPeak = (std::max)(repeat(out.vertical), repeat(out.horizontal));
		}
		out.mean = total / n;
		// Latch review 2026-10-17: the spread and the quadrant means (cut shape, flat bars).
		{
			double q[4] = {}, sq = 0.0;
			const int h = n / 2;
			for (int y = 0; y < n; ++y)
			{
				const float* row = luma + static_cast<size_t>(y) * stride;
				for (int x = 0; x < n; ++x)
				{
					const double v = row[x];
					q[(y >= h ? 2 : 0) + (x >= h ? 1 : 0)] += v;
					sq += (v - out.mean) * (v - out.mean);
				}
			}
			for (int i = 0; i < 4; ++i) out.quadrants[i] = q[i] / (static_cast<double>(h) * h);
			out.spread = std::sqrt(sq / (static_cast<double>(n) * n));
			// Bars: constant (two codes) dark (a tenth of the range) full columns / rows from each edge (shared U8 PictureRect).
			const VpUnit::PictureRect::TileBars bars = VpUnit::PictureRect::DetectTileBars(luma, stride, n, codeMaximum);
			out.barLeft = bars.left;
			out.barRight = bars.right;
			out.barTop = bars.top;
			out.barBottom = bars.bottom;
		}
		// The coding measure (P16 kCodingEvidence) is the regions unit's: the monitor Acquires it; Analyse leaves `out.coding` as it is.
		return true;
	}

	double Peakiness(const Spectrum& spectrum)
	{
		const int n = spectrum.n;
		if (!PowerOfTwo(n) || spectrum.vertical.size() != static_cast<size_t>(n / 2 + 1)) return 0.0;
		double result = 0.0;
		for (const std::vector<double>* power : { &spectrum.vertical, &spectrum.horizontal })
		{
			std::vector<double> band;
			double peak = 0.0;
			for (int k = n / 16; k < n / 2; ++k)
			{
				if (BlockHarmonic(k, n)) continue;
				band.push_back((*power)[static_cast<size_t>(k)]);
				peak = (std::max)(peak, (*power)[static_cast<size_t>(k)]);
			}
			if (band.empty()) continue;
			const double median = RobustStats::Median(std::move(band), RobustStats::MedianRule::Upper);
			result = (std::max)(result, median > 0.0 ? peak / median : 0.0);
		}
		return result;
	}

	bool Informative(const Spectrum& spectrum, const Thresholds& t)
	{
		// The lower picture band stands well above the quantisation floor
		// (variance step^2 / 12) on both axes: flat or dark tiles carry no evidence.
		const int n = spectrum.n;
		if (!PowerOfTwo(n) || spectrum.vertical.size() != static_cast<size_t>(n / 2 + 1) || spectrum.horizontal.size() != spectrum.vertical.size())
			return false;
		const double effStepCodes = (t.effectiveStepCodes > 0.0) ? t.effectiveStepCodes : 1.0;
		const double step = effStepCodes / (std::max)(1, t.codeMaximum);
		const double floor = std::log10(step * step / 12.0);
		for (const std::vector<double>* power : { &spectrum.vertical, &spectrum.horizontal })
		{
			double sum = 0.0;
			int count = 0;
			for (int k = (std::max)(2, n / 32); k <= n / 8; ++k)
				if (!BlockHarmonic(k, n)) { sum += std::log10((std::max)((*power)[k], 1e-20)); ++count; }
			if (count == 0 || sum / count < floor + t.informativeDecades) return false;
		}
		return true;
	}

	MirrorPeak FindPeak(const std::vector<double>& curve, int n, const Thresholds& t)
	{
		MirrorPeak peak;
		if (!PowerOfTwo(n) || curve.size() != static_cast<size_t>(n)) return peak;
		const int from = (std::max)(n / 8, static_cast<int>(std::ceil(t.minimumRatio * n)));
		const int to = (std::min)(n - 1, static_cast<int>(std::floor(t.maximumRatio * n)));
		// The 8x8 block grid (coding edges) is coherent at every multiple of
		// 1/8: a candidate there counts only when it stands clear of the other
		// grid positions (an upscale is coherent at its own rate alone).
		auto level = [&](int m) {
			double v = 0.0;
			for (int j = m - 2; j <= m + 2; ++j) if (j >= 0 && j < n) v = (std::max)(v, curve[j]);
			return v;
		};
		auto gridIndex = [&](int m) {
			const int j = static_cast<int>(std::lround(8.0 * m / n));
			return std::abs(m - j * n / 8) <= 2 ? j : -1;
		};
		// Coding edges light the grid positions unevenly (7/8 strongest), so a
		// grid candidate counts only when the rest of the grid is quiet - no
		// coding signature at all - and it stands clear of it.
		peak.grid = level(7 * n / 8);   // the coding signature (see allowed)
		auto gridQuietExcept = [&](int j) {
			double others = 0.0;
			for (int g = 2; g <= 7; ++g) if (g != j) others = (std::max)(others, level(g * n / 8));
			return others;
		};
		// Block edges make grid position j/8 coherent in proportion to the
		// block pattern's (8 - j)th harmonic: 7/8 follows its fundamental, so
		// 7/8 is the coding signature itself and never read as an upscale (a
		// source that really is 7/8 of the height stays native - the safe way).
		// Variable-bitrate streams (owner 2026-10-16): HEVC / AV1 code with 16x16
		// and 32x32 transforms too, whose edges light the odd j/16 and j/32 the
		// same way the 8x8 grid lights j/8 - (P-1)/P is each grid's signature
		// (found: 15/16 = 0.937 and 29/32 = 0.906 on coded 1080 streams, so the
		// frame read native and would have disengaged auto). (P-1)/P is never
		// accepted; another odd position only when that grid is quiet or it
		// stands above both of its grid neighbours.
		auto allowedOnGrid = [&](int m, int P) {
			if (n / P < 4) return true;   // too few bins per grid step to tell
			const int j = static_cast<int>(std::lround(static_cast<double>(P) * m / n));
			if (j % 2 == 0 || std::abs(m - j * n / P) > 1) return true;
			if (j == P - 1) return false;
			if (level((P - 1) * n / P) < t.gridQuiet) return true;
			const double neighbours = (std::max)(level((j - 2) * n / P), j + 2 < P ? level((j + 2) * n / P) : 0.0);
			return curve[m] >= neighbours + t.gridPeakMargin;
		};
		auto allowed = [&](int m) {
			if (!allowedOnGrid(m, 16) || !allowedOnGrid(m, 32)) return false;
			const int j = gridIndex(m);
			if (j <= 0) return true;
			if (j == 7) return false;
			const double others = gridQuietExcept(j);
			if (others < t.gridQuiet && curve[m] >= others + t.gridMargin) return true;
			// With coding present the grid rises steadily towards 7/8 (each
			// position follows a lower harmonic than the next); an upscale on
			// a grid position stands above both grid neighbours instead.
			// Measured on the real clips: coded genuine 4K at 4/8 at most 0.14
			// with 7/8 at 0.77; a coded 2x upscale 0.66-0.88 at 4/8, at least
			// 0.13 above 3/8 and 5/8.
			const double neighbours = (std::max)(level((j - 1) * n / 8), level((j + 1) * n / 8));
			return curve[m] >= neighbours + t.gridPeakMargin;
		};
		int best = -1;
		double bestValue = 0.0;
		for (int m = from; m <= to; ++m)
			if (allowed(m) && curve[m] > bestValue) { bestValue = curve[m]; best = m; }
		if (best < 0) return peak;
		// A resample at rate r is periodic in r, so it is coherent at 2r and 3r
		// too: take the fundamental (the lowest rate nearly as strong).
		for (int d = 3; d >= 2; --d)
		{
			const int centre = static_cast<int>(std::lround(static_cast<double>(best) / d));
			int sub = -1;
			double subValue = 0.0;
			for (int m = centre - 2; m <= centre + 2; ++m)
				if (m >= from && m <= to && allowed(m) && curve[m] > subValue) { subValue = curve[m]; sub = m; }
			if (sub >= 0 && subValue >= t.harmonicShare * bestValue && subValue >= t.coherence)
			{
				best = sub;
				bestValue = subValue;
				break;
			}
		}
		// Runner-up away from the peak (how unique it is).
		for (int m = from; m <= to; ++m) if (std::abs(m - best) > 3) peak.runnerUp = (std::max)(peak.runnerUp, curve[m]);
		// Planner G1 (2026-10-16): periodic content (grilles, bricks, text) locks its
		// harmonics at many unrelated rates - a comb of strong isolated peaks. Count the
		// strong local maxima that are not harmonics of the chosen rate (k x best) and not
		// coding-grid positions (j/8, odd j/16, odd j/32).
		{
			const double strong = (std::max)(t.coherence, 0.8 * bestValue);
			auto onGrid = [&](int m) {
				for (int P : { 8, 16, 32 })
				{
					const int step = n / P;
					if (step < 2) continue;
					const int j = static_cast<int>(std::lround(static_cast<double>(m) / step));
					if (std::abs(m - j * step) <= (P == 8 ? 2 : 1)) return true;
				}
				return false;
			};
			for (int m = from + 1; m < to; ++m)
			{
				if (curve[m] < strong || curve[m] < curve[m - 1] || curve[m] < curve[m + 1] || std::abs(m - best) <= 3) continue;
				bool harmonic = false;
				for (int k = 2; k <= 6 && !harmonic; ++k) harmonic = std::abs(m - k * best) <= 3;
				if (!harmonic && !onGrid(m)) ++peak.foreignPeaks;
			}
			for (int m = from; m <= to; ++m)
			{
				bool harmonic = false;
				for (int k = 1; k <= 6 && !harmonic; ++k) harmonic = std::abs(m - k * best) <= 3;
				if (!harmonic) peak.outranked = (std::max)(peak.outranked, curve[m] - bestValue);
			}
		}
		// Sub-bin position (parabola through the peak and its neighbours).
		double offset = 0.0;
		if (best > 0 && best < n - 1)
		{
			const double a = curve[best - 1], b = curve[best], c = curve[best + 1], d = a - 2.0 * b + c;
			if (d < 0.0) offset = (std::max)(-0.5, (std::min)(0.5, 0.5 * (a - c) / d));
		}
		peak.coherence = bestValue;
		peak.ratio = (best + offset) / n;
		{
			std::vector<double> body(curve.begin() + from, curve.begin() + to + 1);
			peak.floor = body.empty() ? 0.0 : RobustStats::Median(std::move(body), RobustStats::MedianRule::Upper);
		}
		return peak;
	}

	namespace
	{
		// One tile's mirror coherence at `ratio` (the strongest within two candidates).
		double CoherenceAt(const std::vector<double>& curve, double ratio, int n)
		{
			if (curve.size() != static_cast<size_t>(n) || ratio <= 0.0 || ratio >= 1.0) return 0.0;
			const int centre = static_cast<int>(std::lround(ratio * n));
			double v = 0.0;
			for (int m = centre - 2; m <= centre + 2; ++m) if (m >= 0 && m < n) v = (std::max)(v, curve[static_cast<size_t>(m)]);
			return v;
		}

		// One tile's curve floor (its median over the candidates, as MirrorPeak::floor): low
		// beside a resample, high for sharp edges and text (coherent at almost every rate).
		double CurveFloor(const std::vector<double>& curve, int n, const Thresholds& t)
		{
			const int from = (std::max)(n / 8, static_cast<int>(std::ceil(t.minimumRatio * n)));
			const int to = (std::min)(n - 1, static_cast<int>(std::floor(t.maximumRatio * n)));
			if (curve.size() != static_cast<size_t>(n) || to < from) return 0.0;
			std::vector<double> body(curve.begin() + from, curve.begin() + to + 1);
			assert(!body.empty());
			return RobustStats::Median(std::move(body), RobustStats::MedianRule::Upper);
		}

		// Mixed screens (Thresholds::mixedGuard; owner 2026-10-16): the frame read lower on the
		// averaged curves; look for tiles holding native-resolution content at that rate - a UI
		// around or over the video. See Thresholds for the rules.
		void ReadMixedScreen(const std::vector<Spectrum>& tiles, const Thresholds& t, FrameReading& frame, const std::vector<char>& bars)
		{
			const bool both = frame.ratio < 1.0;
			const bool useV = both || frame.ratioV < 1.0, useH = both || frame.ratioH < 1.0;
			if (!useV && !useH) return;
			// Detail is measured at the reading's rate (the both-axes reading uses one rate for both
			// axes, as DetailAbove); resampling per axis at that axis's own rate.
			const int axes = (useV ? 1 : 0) | (useH ? 2 : 0);
			const double rate = both ? frame.ratio : (useV ? frame.ratioV : frame.ratioH);
			const double rateV = frame.vertical.ratio, rateH = frame.horizontal.ratio;
			if (tiles.empty()) return;
			const int n = tiles.front().n;
			const double effStepCodes = (t.effectiveStepCodes > 0.0) ? t.effectiveStepCodes : 1.0;
			const double step = effStepCodes / (std::max)(1, t.codeMaximum);
			const double floorLevel = std::log10(step * step / 12.0) + t.mixedDetailFloorDecades;
			const bool textGuard = t.textBand > 0.0 && t.textBand <= 1.0;
			struct View { bool valid = false, coherent = false, incoherent = false, informative = false; double detail = 0.0, level = 0.0; };
			std::vector<View> views(tiles.size());
			std::vector<double> reference;
			// One-pixel full-contrast steps (Spectrum::sharpSteps): an upscale spreads every edge over
			// 1 / r pixels (measured: 0.0000 at r 1/3, 0.0001 at 1/2, 0.0015 at 2/3, 0.004 at 3/4),
			// native picture holds 0.014 - 0.018 and UI text 0.03 - 0.05. Such a tile is native, never
			// the resampled picture; not text-like (not a subtitle band) it is UI - also when it is
			// what made the frame read lower (evenly spaced UI text lines are mirror-coherent and can
			// read a false rate, ~0.3 measured, with no resampled tile at that rate at all).
			const bool sharpRule = t.mixedRowGuard && t.mixedSharpSteps > 0.0;
			// On the axes read: a one-axis upscale is native - and sharp - across the other axis.
			auto sharpness = [&](const Spectrum& s) {
				return useV && useH ? s.sharpSteps : useV ? s.sharpStepsV : s.sharpStepsH;
			};
			int sharpUi = 0;
			for (size_t i = 0; i < tiles.size(); ++i)
			{
				const Spectrum& s = tiles[i];
				// Latch fixes: a player-added bar's edge is not native UI.
				if (i < bars.size() && bars[i]) continue;
				if (sharpRule && s.n == n && sharpness(s) >= t.mixedSharpSteps && s.textBand < t.mixedTextBand && Informative(s, t)) ++sharpUi;
				if (s.n != n || s.vertical.size() != static_cast<size_t>(n / 2 + 1) || s.horizontal.size() != s.vertical.size() ||
					s.mirrorVertical.size() != static_cast<size_t>(n) || s.mirrorHorizontal.size() != static_cast<size_t>(n))
					continue;
				View& v = views[i];
				double level = 0.0;
				const double detail = DetailAbove(s, rate, axes, &level);
				if (std::isinf(detail)) continue;
				const double cohV = CoherenceAt(s.mirrorVertical, rateV, n), cohH = CoherenceAt(s.mirrorHorizontal, rateH, n);
				v.valid = true;
				v.detail = detail;
				v.level = level;
				// Resampled at the rate on an axis read (one tile's coherence can dip below the frame
				// threshold on one axis: 0.36 / 0.53 measured on a clean 2x upscale; native detail
				// reads 0.03 - 0.13 on both), or on none of them.
				v.coherent = (useV && cohV >= t.coherence) || (useH && cohH >= t.coherence);
				v.incoherent = !v.coherent;
				v.informative = Informative(s, t);
				const bool excluded = (textGuard && s.textBand >= t.textBand) || (t.periodicPeak > 0.0 && s.periodicPeak >= t.periodicPeak);
				const double curveFloor = (std::max)(useV ? CurveFloor(s.mirrorVertical, n, t) : 0.0, useH ? CurveFloor(s.mirrorHorizontal, n, t) : 0.0);
				// The resampled picture: the tiles that carry the reading themselves - not text or
				// sharp edges, which are coherent at every rate (a high floor) and hold native detail.
				const bool sharp = t.mixedSharpSteps > 0.0 && sharpness(s) >= t.mixedSharpSteps;
				if (v.coherent && v.informative && !excluded && !sharp && s.textBand < t.mixedTextBand && curveFloor <= t.maximumFloor) reference.push_back(detail);
			}
			frame.mixedSharpTiles = sharpUi;
			if (sharpUi > 0)
			{
				frame.mixed = true;
				frame.mixedRatio = both ? frame.ratio : rate;
				frame.ratio = frame.ratioV = frame.ratioH = 1.0;
				return;
			}
			// No tile is resampled on its own (the reading came from the average only): nothing to
			// compare with - left as before.
			if (reference.empty()) return;
			// The lower quartile, not the median: tiles of native text over a dimmed video (a panel,
			// a menu) are partly coherent and can make up half of the candidates; the resampled
			// tiles themselves agree within ~0.15 decades, so the quartile moves them little.
			const size_t quartile = reference.size() / 4;
			const double resampled = RobustStats::NthSmallest(reference, quartile);
			const int count = static_cast<int>(tiles.size());
			// Each tile's centre (normalised): the explicit centres, else the gridColumns layout.
			std::vector<float> cx(tiles.size()), cy(tiles.size());
			if (t.tileX.size() == tiles.size() && t.tileY.size() == tiles.size()) { cx = t.tileX; cy = t.tileY; }
			else
			{
				const int columns = t.gridColumns > 0 ? (std::min)(t.gridColumns, count) : count;
				const int gridRows = (count + columns - 1) / columns;
				for (int i = 0; i < count; ++i)
				{
					cx[static_cast<size_t>(i)] = static_cast<float>((i % columns + 0.5) / columns);
					cy[static_cast<size_t>(i)] = static_cast<float>((i / columns + 0.5) / gridRows);
				}
			}
			std::vector<float> overlayX, overlayY;
			int picture = 0, overlay = 0, ui = 0;
			for (size_t i = 0; i < tiles.size(); ++i)
			{
				const View& v = views[i];
				if (!v.valid || v.detail < resampled + t.mixedDetailDecades || v.level < floorLevel) continue;
				const bool textLike = tiles[i].textBand >= t.mixedTextBand;
				if (!textLike && v.incoherent && v.informative) { ++picture; continue; }
				++overlay;
				// Native detail over (or beside) the resampled picture that is not a band of one or
				// two text lines: UI, wherever it sits (a single row included).
				// Three or more text lines in one tile are a UI panel or menu, not subtitles (one or two
				// lines), whatever the band share reads (a panel's lines spaced near a quarter tile
				// read 0.36 - 0.5, at the text-like threshold).
				if (!textLike || (t.mixedTextLines > 0 && tiles[i].textLines >= t.mixedTextLines)) ++ui;
				overlayX.push_back(cx[i]);
				overlayY.push_back(cy[i]);
			}
			// Rows / columns: distinct centres (a 1e-3 of the picture apart).
			auto distinct = [](std::vector<float> v) {
				std::sort(v.begin(), v.end());
				int k = 0;
				for (size_t i = 0; i < v.size(); ++i) if (i == 0 || v[i] - v[i - 1] > 1e-3f) ++k;
				return k;
			};
			int rowMost = 0;
			for (size_t i = 0; i < overlayY.size(); ++i)
			{
				int same = 0;
				for (const float y : overlayY) same += std::fabs(y - overlayY[i]) <= 1e-3f ? 1 : 0;
				rowMost = (std::max)(rowMost, same);
			}
			frame.mixedUiTiles = ui;
			frame.mixedRowMost = rowMost;
			frame.mixedPictureTiles = picture;
			frame.mixedOverlayTiles = overlay;
			frame.mixedOverlayRows = distinct(overlayY);
			frame.mixedOverlayColumns = distinct(overlayX);
			// The spread: overlay far enough apart both ways (the 4 x 2 grid: two rows and two
			// columns, exactly as before; a subtitle band never spans 0.3 of the height).
			const bool spread = !overlayY.empty() &&
				*std::max_element(overlayY.begin(), overlayY.end()) - *std::min_element(overlayY.begin(), overlayY.end()) >= t.mixedSpreadHeight - 1e-6 &&
				*std::max_element(overlayX.begin(), overlayX.end()) - *std::min_element(overlayX.begin(), overlayX.end()) >= t.mixedSpreadWidth - 1e-6;
			const bool row = (t.mixedRowGuard && ui > 0) || (t.mixedRowTiles > 0 && frame.mixedRowMost >= t.mixedRowTiles);
			if ((t.mixedPictureTiles > 0 && picture >= t.mixedPictureTiles) || spread || row)
			{
				frame.mixed = true;
				frame.mixedRatio = both ? frame.ratio : rate;
				frame.ratio = frame.ratioV = frame.ratioH = 1.0;
			}
		}
	}

	FrameReading ReadFrame(const std::vector<Spectrum>& tiles, const Thresholds& t)
	{
		FrameReading frame;
		frame.distributionUnavailable = t.codingUnavailable;
		frame.tiles = static_cast<int>(tiles.size());
		if (tiles.empty()) return frame;
		const int n = tiles.front().n;
		std::vector<double> vertical(static_cast<size_t>((std::max)(n, 0)), 0.0), horizontal(vertical.size(), 0.0);
		double sum = 0.0, signature = 0.0;
		// The mean and signature from the base tiles only (Thresholds::signatureTiles).
		const size_t signatureTiles = t.signatureTiles > 0 && static_cast<size_t>(t.signatureTiles) < tiles.size()
			? static_cast<size_t>(t.signatureTiles) : tiles.size();
		// Latch fixes: flat bar tiles (near-constant at or near black) carry no shape and no level.
		const double codeStep = 1.0 / (std::max)(1, t.codeMaximum);
		frame.blackLevel = t.blackLevel;
		frame.noiseLevel = t.flatSpreadCodes * codeStep;
		auto flatBar = [&](const Spectrum& s) {
			return s.spread <= t.flatSpreadCodes * codeStep && s.mean <= t.blackLevel + t.nearBlackShare * (1.0 - t.blackLevel);
		};
		// Latch fixes: bar tiles (see Thresholds::latchFixes) - by the tile centres, else the grid.
		std::vector<float> centreX(tiles.size(), 0.5f), centreY(tiles.size(), 0.5f);
		if (t.tileX.size() == tiles.size() && t.tileY.size() == tiles.size()) { centreX = t.tileX; centreY = t.tileY; }
		else
		{
			const int count = static_cast<int>(tiles.size());
			const int columns = t.gridColumns > 0 ? (std::min)(t.gridColumns, count) : count;
			const int gridRows = (count + columns - 1) / columns;
			for (int i = 0; i < count; ++i)
			{
				centreX[static_cast<size_t>(i)] = static_cast<float>((i % columns + 0.5) / columns);
				centreY[static_cast<size_t>(i)] = static_cast<float>((i / columns + 0.5) / gridRows);
			}
		}
		auto barTile = [&](size_t i) {
			if (!t.latchFixes) return false;
			const Spectrum& s = tiles[i];
			const int minimum = (std::max)(1, static_cast<int>(std::ceil(t.barMinimumShare * s.n)));
			if (s.barLeft >= s.n || s.barTop >= s.n) return false;   // all flat: no picture to protect
			return (centreX[i] < 0.3f && s.barLeft >= minimum) || (centreX[i] > 0.7f && s.barRight >= minimum) ||
				(centreY[i] < 0.3f && s.barTop >= minimum) || (centreY[i] > 0.7f && s.barBottom >= minimum);
		};
		std::vector<char> bars(tiles.size(), 0);
		for (size_t i = 0; i < tiles.size(); ++i) bars[i] = barTile(i) ? 1 : 0;
		size_t counted = 0;
		bool allFlat = true;
		for (size_t i = 0; i < tiles.size(); ++i) allFlat = allFlat && flatBar(tiles[i]);
		for (size_t i = 0; i < tiles.size(); ++i)
		{
			const Spectrum& s = tiles[i];
			if (i < signatureTiles)
			{
				const bool isFlatBar = t.latchFixes && flatBar(s);
				if (t.latchFixes)
				{
					for (int q = 0; q < 4; ++q) { frame.pattern.push_back(s.quadrants[q]); frame.patternFlat.push_back(isFlatBar ? 1 : 0); }
					// h3-latch: the luma distribution of the same (not flat bar) tiles, from their code histograms.
					if (!isFlatBar && !s.coding.histogram.empty())
					{
						if (frame.distribution.empty()) frame.distribution.assign(static_cast<size_t>(kDistributionBins), 0.0);
						const size_t codes = s.coding.histogram.size();
						for (size_t v = 0; v < codes; ++v)
							frame.distribution[(std::min)(static_cast<size_t>(kDistributionBins - 1), v * kDistributionBins / codes)] += s.coding.histogram[v];
					}
				}
				// A flat bar tile stays out of the mean / signature unless every tile is flat (black).
				if (!isFlatBar || allFlat)
				{
					sum += s.mean;
					signature += s.mean * static_cast<double>(i + 1);
					++counted;
				}
			}
			frame.peakiness = (std::max)(frame.peakiness, Peakiness(s));
			if (t.textBand > 0.0 && t.textBand <= 1.0 && s.textBand >= t.textBand) { ++frame.textTiles; continue; }
			if (t.periodicPeak > 0.0 && s.periodicPeak >= t.periodicPeak) { ++frame.periodicTiles; continue; }
			if (s.n != n || !Informative(s, t) || s.mirrorVertical.size() != vertical.size() || s.mirrorHorizontal.size() != vertical.size()) continue;
			// Latch fixes: a tile holding a player-added bar (its sharp edge is coherent at every rate):
			// left out (evidence only lost).
			if (barTile(i)) { ++frame.barTiles; continue; }
			++frame.informativeTiles;
			frame.contrast += s.spread;
			for (size_t m = 0; m < vertical.size(); ++m) { vertical[m] += s.mirrorVertical[m]; horizontal[m] += s.mirrorHorizontal[m]; }
			if (frame.verticalPower.empty()) { frame.verticalPower.assign(s.vertical.size(), 0.0); frame.horizontalPower.assign(s.horizontal.size(), 0.0); }
			for (size_t k = 0; k < frame.verticalPower.size() && k < s.vertical.size() && k < s.horizontal.size(); ++k)
			{
				frame.verticalPower[k] += s.vertical[k];
				frame.horizontalPower[k] += s.horizontal[k];
			}
		}
		{
			double total = 0.0;
			for (double v : frame.distribution) total += v;
			if (total > 0.0) for (double& v : frame.distribution) v /= total;
			else frame.distribution.clear();
		}
		frame.mean = counted > 0 ? sum / counted : sum / signatureTiles;
		frame.signature = signature;
		{
			// P16 kCodingEvidence: the frame's coding reduction is the owner's (regions/CodingEvidence); this unit only says which tiles
			// may count as grid evidence (an exactly periodic tile's own repeat looks like a grid; planner Q5).
			std::vector<const VpUnit::CodingEvidence::TileMeasure*> measures;
			std::vector<char> eligible;
			measures.reserve(tiles.size());
			eligible.reserve(tiles.size());
			for (const Spectrum& s : tiles) { measures.push_back(&s.coding); eligible.push_back(s.periodicPeak < 0.9 ? 1 : 0); }
			frame.coding = VpUnit::CodingEvidence::ReduceFrame(measures, eligible, t.codingFixes);
			frame.effectiveBits = frame.coding.effectiveBits;
			frame.bandShare = frame.coding.bandShare;
			frame.bitrateQuality = frame.coding.bitrateQuality;
		}
		frame.black = t.latchFixes && allFlat;
		{
			// The rounding floor at the effective bit depth (8-bit content in a 10-bit signal rounds
			// in steps of 4 codes), the signal's own when unknown.
			const double signalBits = std::log2(static_cast<double>((std::max)(1, t.codeMaximum)) + 1.0);
			double step = codeStep;
			// Integration 2026-10-17: with source_coding_fixes the occupancy reading puts 8-bit
			// content in a 10-bit signal near 8.8 bits; snap it to the content's level as
			// VpDebander::Strength does (within 0.5 bit of the signal = the signal's depth).
			double bits = frame.effectiveBits;
			if (t.codingFixes && bits > 0.0)
				bits = bits >= signalBits - 0.5 ? signalBits : std::floor(bits + 0.1);
			if (bits > 0.0 && bits < signalBits) step *= std::pow(2.0, signalBits - bits);
			frame.quantisationFloor = std::log10(step * step / 12.0);
			// SOTA #1 (opt-in, default OFF): heteroscedastic HDR PQ/HLG quantization floor scaled by
			// exact ST 2084 / HLG local-vs-midtone EOTF derivative ratio and bit-depth step while preserving
			// the effective-bits multiplier (L-1: consistent normalized code-step domain).
			if (t.hdrPerceptualNoiseFloor && t.hdrTransfer != 0)
			{
				const SourceIdentity::Chain::HdrTransfer tr = (t.hdrTransfer == 1)
					? SourceIdentity::Chain::HdrTransfer::Pq
					: SourceIdentity::Chain::HdrTransfer::Hlg;
				const double code10 = frame.mean * 1023.0;
				const double stepRatio = SourceIdentity::Chain::PerceptualCodeStepRatio(tr, code10, t.hdrLimitedRange);
				const double effMult = (codeStep > 0.0) ? (step / codeStep) : 1.0;
				const double hdrStep = SourceIdentity::Chain::QuantStepNorm(t.hdrBitDepth, t.hdrLimitedRange) * effMult;
				const double floorPower = (hdrStep * hdrStep / 12.0) * (stepRatio * stepRatio);
				// SID fix M7 (guardrail 1): raising the floor moves readings towards "upscaled"; with no calibrated native null for
				// this statistic it is recorded (hdrPerceptualFloor) and the W1 floor decides.
				if (floorPower > 0.0 && std::isfinite(floorPower))
				{
					frame.hdrPerceptualFloor = std::log10(floorPower);
					if (SourceIdentity::Chain::Gates::kHdrPerceptualFloorNullCalibrated)
						frame.quantisationFloor = frame.hdrPerceptualFloor;
				}
			}
		}
		if (frame.informativeTiles == 0) { frame.contrast = 0.0; return frame; }
		frame.contrast = t.latchFixes ? frame.contrast / frame.informativeTiles / (std::max)(1e-6, 1.0 - t.blackLevel) : 0.0;
		for (size_t m = 0; m < vertical.size(); ++m) { vertical[m] /= frame.informativeTiles; horizontal[m] /= frame.informativeTiles; }
		for (double& p : frame.verticalPower) p /= frame.informativeTiles;
		for (double& p : frame.horizontalPower) p /= frame.informativeTiles;
		frame.verticalCurve = vertical;
		frame.horizontalCurve = horizontal;
		frame.vertical = FindPeak(vertical, n, t);
		frame.horizontal = FindPeak(horizontal, n, t);
		// Variable bitrate (owner 2026-10-16): under hard coding a coding-grid position
		// can edge out the true rate on one axis (found: 29/32 at 0.512 against 1080's
		// 0.509 on 32-px blocks, while the other axis read 1080 cleanly). When the axes
		// disagree and one axis's curve holds the other axis's rate nearly as strongly
		// as its own peak (and above the threshold), the axes agree on that rate. Real
		// detail is never this coherent (0.1-0.2), so native content is unaffected;
		// a true anisotropic upscale has no such second peak and is left alone.
		auto agree = [&](MirrorPeak& self, const std::vector<double>& curve, const MirrorPeak& other) {
			if (other.coherence < t.coherence || std::fabs(self.ratio - other.ratio) <= 0.02) return;
			const int centre = static_cast<int>(std::lround(other.ratio * n));
			double there = 0.0;
			for (int m = centre - 2; m <= centre + 2; ++m) if (m >= 0 && m < n) there = (std::max)(there, curve[m]);
			if (there >= t.coherence && there >= self.coherence - t.axisAgreement)
			{
				self.ratio = other.ratio;
				self.coherence = there;
			}
		};
		if (frame.vertical.coherence >= frame.horizontal.coherence) agree(frame.horizontal, horizontal, frame.vertical);
		else agree(frame.vertical, vertical, frame.horizontal);
		// Both axes resampled (a uniform upscale), else native: real detail on
		// either axis must survive. Anamorphic sources take the larger ratio so
		// nothing either axis holds is lost.
		// Planner G1: a high curve floor is periodic content, not a resample (either axis).
		const bool quietV = frame.vertical.floor <= t.maximumFloor && frame.vertical.foreignPeaks < 2 && frame.vertical.outranked <= 0.1;
		const bool quietH = frame.horizontal.floor <= t.maximumFloor && frame.horizontal.foreignPeaks < 2 && frame.horizontal.outranked <= 0.1;
		if (frame.vertical.coherence >= t.coherence && frame.horizontal.coherence >= t.coherence && quietV && quietH)
			frame.ratio = (std::max)(frame.vertical.ratio, frame.horizontal.ratio);
		// Per axis, at the stricter single-axis coherence.
		frame.ratioV = frame.vertical.coherence >= t.singleAxisCoherence && quietV && frame.vertical.ratio <= t.singleAxisMaximumRatio ? frame.vertical.ratio : 1.0;
		frame.ratioH = frame.horizontal.coherence >= t.singleAxisCoherence && quietH && frame.horizontal.ratio <= t.singleAxisMaximumRatio ? frame.horizontal.ratio : 1.0;
		// Mixed screens: a lower reading with native UI in the frame reads native (off: as before).
		if (t.mixedGuard && (frame.ratio < 1.0 || frame.ratioV < 1.0 || frame.ratioH < 1.0)) ReadMixedScreen(tiles, t, frame, bars);
		return frame;
	}

	namespace
	{
		// DetailAbove on a pair of power spectra (bins 0..n/2). `axes`: 1 vertical, 2 horizontal,
		// 3 both (the larger). `level`: the above band's mean log10 power on the axis chosen.
		double DetailAboveSpectra(const std::vector<double>& vertical, const std::vector<double>& horizontal, double ratio, int axes, double* level)
		{
			const double unknown = std::numeric_limits<double>::infinity();
			const size_t bins = vertical.size();
			if (ratio <= 0.0 || ratio >= 1.0 || bins < 33 || horizontal.size() != bins || (axes & 3) == 0) return unknown;
			const int half = static_cast<int>(bins) - 1;   // n / 2
			const int n = 2 * half;
			const double cut = ratio * half;               // r's Nyquist, in bins
			// Below: the top of the source's own band; above: past the kernel's transition,
			// short of the signal's own Nyquist. Block-coding harmonics are left out.
			const int b0 = static_cast<int>(std::ceil(0.55 * cut)), b1 = static_cast<int>(std::floor(0.9 * cut));
			const int a0 = static_cast<int>(std::ceil(1.15 * cut)), a1 = (std::min)(static_cast<int>(std::floor(0.97 * half)), a0 + (std::max)(4, b1 - b0));
			if (a1 - a0 < 3 || b1 - b0 < 3) return unknown;
			double best = -unknown;
			for (int axis = 0; axis < 2; ++axis)
			{
				if (!(axes & (1 << axis))) continue;
				const std::vector<double>& power = axis == 0 ? vertical : horizontal;
				auto band = [&](int from, int to) {
					double sum = 0.0;
					int count = 0;
					for (int k = from; k <= to; ++k)
						if (!BlockHarmonic(k, n)) { sum += std::log10((std::max)(power[k], 1e-20)); ++count; }
					return count > 0 ? sum / count : 0.0;
				};
				const double above = band(a0, a1), d = above - band(b0, b1);
				if (d > best)
				{
					best = d;
					if (level) *level = above;
				}
			}
			return best;
		}

		// M8 / LOW-2: Measure whether genuine flat white TPDF dither sits in the Nyquist tail [0.80*half, 0.97*half]
		// rather than assuming TPDF unconditionally (which would apply a 4.5x starvation gate on undithered frames).
		double MeasureTpdfTailFloor(const FrameReading& frame, double ratio)
		{
			const size_t bins = frame.verticalPower.size();
			if (!std::isfinite(ratio) || !(ratio > 0.0) || !(ratio < 1.0) ||
				bins < 33 || frame.horizontalPower.size() != bins ||
				!std::isfinite(frame.quantisationFloor) || !(frame.quantisationFloor > -20.0) || !(frame.quantisationFloor < 0.0))
			{
				return 0.0;
			}
			const double baseFloorPower = std::pow(10.0, frame.quantisationFloor);
			constexpr double kLineGateFactor = 1.5;
			constexpr double kPowerGateMult = kLineGateFactor * kLineGateFactor;
			constexpr double kTailSfmMin = 7.0 / 8.0;
			constexpr double kMaxTailLogSlope = 0.5;
			const double tpdfMinTail = kLineGateFactor * baseFloorPower;
			const double tpdfMaxTail = kPowerGateMult * 2.0 * baseFloorPower;

			const int half = static_cast<int>(bins) - 1;
			const int n = 2 * half;
			const double cut = ratio * static_cast<double>(half);
			const int b0 = static_cast<int>(std::ceil(0.55 * cut));
			const int b1 = static_cast<int>(std::floor(0.9 * cut));
			const int a0 = static_cast<int>(std::ceil(1.15 * cut));
			const int a1 = (std::min)(static_cast<int>(std::floor(0.97 * static_cast<double>(half))), a0 + (std::max)(4, b1 - b0));
			const int tail0 = static_cast<int>(std::ceil(0.80 * static_cast<double>(half)));
			const int tail1 = static_cast<int>(std::floor(0.97 * static_cast<double>(half)));
			if (a1 - a0 < 3 || b1 - b0 < 3 || b0 < 1 || a1 > half || !(tail0 > a1) || tail1 - tail0 < 3)
				return 0.0;

			double tailMean[2] = { 0.0, 0.0 };
			for (int axis = 0; axis < 2; ++axis)
			{
				const std::vector<double>& power = axis == 0 ? frame.verticalPower : frame.horizontalPower;
				double sumTail = 0.0;
				double sumLogTail = 0.0;
				int cntTail = 0;
				for (int k = tail0; k <= tail1; ++k)
				{
					if (BlockHarmonic(k, n))
						continue;
					const double p = power[static_cast<size_t>(k)];
					if (!std::isfinite(p) || !(p > 0.0))
						return 0.0;
					sumTail += p;
					sumLogTail += std::log(p);
					++cntTail;
				}
				if (cntTail < 3)
					return 0.0;
				const double meanT = sumTail / static_cast<double>(cntTail);
				const double sfmT = std::exp(sumLogTail / static_cast<double>(cntTail)) / meanT;
				if (!(sfmT >= kTailSfmMin) || !(meanT >= tpdfMinTail) || !(meanT <= tpdfMaxTail))
					return 0.0;

				double sumAbove = 0.0;
				int cntAbove = 0;
				for (int k = a0; k <= a1; ++k)
				{
					if (BlockHarmonic(k, n))
						continue;
					const double p = power[static_cast<size_t>(k)];
					if (!std::isfinite(p) || p < 0.0)
						return 0.0;
					sumAbove += p;
					++cntAbove;
				}
				if (cntAbove < 1)
					return 0.0;
				const double meanA = sumAbove / static_cast<double>(cntAbove);
				// Real 1/f native detail decays toward Nyquist; flat white dither does not.
				if (meanA > kLineGateFactor * meanT)
					return 0.0;

				// OLS log-log slope over the full post-cutoff region [a0..tail1] (disjoint tail0 > a1 already verified).
				double sumLogK = 0.0;
				double sumLogP = 0.0;
				int cntPostCut = 0;
				for (int k = a0; k <= tail1; ++k)
				{
					if (BlockHarmonic(k, n))
						continue;
					const double p = power[static_cast<size_t>(k)];
					if (!std::isfinite(p) || !(p > 0.0))
						return 0.0;
					sumLogK += std::log(static_cast<double>(k));
					sumLogP += std::log(p);
					++cntPostCut;
				}
				if (cntPostCut < 3)
					return 0.0;
				const double meanX = sumLogK / static_cast<double>(cntPostCut);
				const double meanY = sumLogP / static_cast<double>(cntPostCut);
				double sxx = 0.0;
				double sxy = 0.0;
				for (int k = a0; k <= tail1; ++k)
				{
					if (BlockHarmonic(k, n))
						continue;
					const double dx = std::log(static_cast<double>(k)) - meanX;
					const double dy = std::log(power[static_cast<size_t>(k)]) - meanY;
					sxx += dx * dx;
					sxy += dx * dy;
				}
				if (!(sxx > 1e-12))
					return 0.0;
				const double slopePostCut = sxy / sxx;
				if (!std::isfinite(slopePostCut) || std::fabs(slopePostCut) > kMaxTailLogSlope)
					return 0.0;

				tailMean[axis] = meanT;
			}
			const double loTail = (std::min)(tailMean[0], tailMean[1]);
			const double hiTail = (std::max)(tailMean[0], tailMean[1]);
			if (hiTail > kLineGateFactor * loTail)
				return 0.0;
			return (std::min)(loTail, 2.0 * baseFloorPower);
		}
	}

	double DetailAbove(const FrameReading& frame, double ratio)
	{
		return DetailAboveSpectra(frame.verticalPower, frame.horizontalPower, ratio, 3, nullptr);
	}

	double DetailAbove(const FrameReading& frame, double ratio, double* level)
	{
		return DetailAboveSpectra(frame.verticalPower, frame.horizontalPower, ratio, 3, level);
	}

	double DitherAwareDetailAbove(
		const FrameReading& frame,
		double ratio,
		bool tpdfDither,
		DitherDetailAboveInfo* info,
		double measuredFloorPowerPerBin)
	{
		if (info != nullptr)
			*info = DitherDetailAboveInfo();
		const double unknown = std::numeric_limits<double>::infinity();
		const size_t bins = frame.verticalPower.size();
		if (!std::isfinite(ratio) || !(ratio > 0.0) || !(ratio < 1.0) ||
			bins < 33 || frame.horizontalPower.size() != bins ||
			!std::isfinite(frame.quantisationFloor) || !(frame.quantisationFloor > -20.0) || !(frame.quantisationFloor < 0.0) ||
			!std::isfinite(measuredFloorPowerPerBin) || measuredFloorPowerPerBin < 0.0)
		{
			return unknown;
		}
		const double baseFloorPower = std::pow(10.0, frame.quantisationFloor);
		const double floorPower = (std::max)((tpdfDither ? 2.0 : 1.0) * baseFloorPower, measuredFloorPowerPerBin);
		constexpr double kLineGateFactor = 1.5;
		constexpr double kPowerGateMult = kLineGateFactor * kLineGateFactor;
		constexpr double kFloorGuardDivisor = 4.0;
		const double epsP = (std::max)(floorPower / (kFloorGuardDivisor * kFloorGuardDivisor), 1e-20);

		const int half = static_cast<int>(bins) - 1;
		const int n = 2 * half;
		const double cut = ratio * static_cast<double>(half);
		const int b0 = static_cast<int>(std::ceil(0.55 * cut));
		const int b1 = static_cast<int>(std::floor(0.9 * cut));
		const int a0 = static_cast<int>(std::ceil(1.15 * cut));
		const int a1 = (std::min)(static_cast<int>(std::floor(0.97 * static_cast<double>(half))), a0 + (std::max)(4, b1 - b0));
		if (a1 - a0 < 3 || b1 - b0 < 3 || b0 < 1 || a1 > half)
			return unknown;

		auto meanLinearBand = [&](const std::vector<double>& power, int from, int to, double& outMean) -> bool {
			double sum = 0.0;
			int count = 0;
			for (int k = from; k <= to; ++k)
			{
				if (BlockHarmonic(k, n))
					continue;
				const double p = power[static_cast<size_t>(k)];
				if (!std::isfinite(p) || p < 0.0)
					return false;
				sum += p;
				++count;
			}
			if (count < 1)
				return false;
			outMean = sum / static_cast<double>(count);
			return true;
		};

		double belowPower[2] = { 0.0, 0.0 };
		double abovePower[2] = { 0.0, 0.0 };
		for (int axis = 0; axis < 2; ++axis)
		{
			const std::vector<double>& power = axis == 0 ? frame.verticalPower : frame.horizontalPower;
			if (!meanLinearBand(power, b0, b1, belowPower[axis]) ||
				!meanLinearBand(power, a0, a1, abovePower[axis]))
			{
				return unknown;
			}
		}

		double rawDecades = -unknown;
		double maxAbovePower = 0.0;
		bool axisAtFloor[2] = { false, false };
		for (int axis = 0; axis < 2; ++axis)
		{
			const double rDec = std::log10((std::max)(abovePower[axis], 1e-20) / (std::max)(belowPower[axis], 1e-20));
			if (rDec > rawDecades)
				rawDecades = rDec;
			if (abovePower[axis] > maxAbovePower)
				maxAbovePower = abovePower[axis];
			axisAtFloor[axis] = (abovePower[axis] <= kPowerGateMult * floorPower);
		}

		const bool allAtFloor = axisAtFloor[0] && axisAtFloor[1];
		double floorSubDecades = -unknown;
		if (allAtFloor)
		{
			for (int axis = 0; axis < 2; ++axis)
			{
				const double exBelow = (std::max)(belowPower[axis] - floorPower, epsP);
				const double d = std::log10(epsP / exBelow);
				if (d > floorSubDecades)
					floorSubDecades = d;
			}
		}
		else
		{
			for (int axis = 0; axis < 2; ++axis)
			{
				if (axisAtFloor[axis])
					continue;
				const double exAbove = (std::max)(abovePower[axis] - floorPower, epsP);
				const double exBelow = (std::max)(belowPower[axis] - floorPower, epsP);
				const double d = std::log10(exAbove / exBelow);
				if (d > floorSubDecades)
					floorSubDecades = d;
			}
		}
		if (!std::isfinite(floorSubDecades) || !std::isfinite(rawDecades))
			return unknown;

		if (info != nullptr)
		{
			info->valid = true;
			info->atDitherFloor = allAtFloor;
			info->hasRealDetailAbove = !allAtFloor;
			info->floorPowerPerBin = floorPower;
			info->maxAbovePower = maxAbovePower;
			info->rawDecades = rawDecades;
			info->floorSubtractedDecades = floorSubDecades;
		}
		return floorSubDecades;
	}

	namespace
	{
		bool ExpectedNaturalDropDecades(
			const FrameReading& frame,
			double ratio,
			double& outExpectedNaturalDrop)
		{
			outExpectedNaturalDrop = 0.0;
			const size_t bins = frame.verticalPower.size();
			if (!std::isfinite(ratio) || !(ratio > 0.0) || !(ratio < 1.0) ||
				bins < 33 || frame.horizontalPower.size() != bins)
			{
				return false;
			}
			const int half = static_cast<int>(bins) - 1;
			const double cut = ratio * static_cast<double>(half);
			const int b0 = static_cast<int>(std::ceil(0.55 * cut));
			const int b1 = static_cast<int>(std::floor(0.9 * cut));
			const int a0 = static_cast<int>(std::ceil(1.15 * cut));
			const int a1 = (std::min)(static_cast<int>(std::floor(0.97 * static_cast<double>(half))), a0 + (std::max)(4, b1 - b0));
			if (a1 - a0 < 3 || b1 - b0 < 3 || b0 < 1 || a1 > half)
				return false;

			const double fBelow = std::sqrt(static_cast<double>(b0) * static_cast<double>(b1));
			const double fAbove = std::sqrt(static_cast<double>(a0) * static_cast<double>(a1));
			if (!(fBelow > 0.0) || !(fAbove > fBelow))
				return false;
			outExpectedNaturalDrop = -2.0 * std::log10(fAbove / fBelow);
			return std::isfinite(outExpectedNaturalDrop);
		}
	}

	bool PositiveDetailAboveNoRef(
		const FrameReading& frame,
		double ratio,
		double detailMarginDecades,
		double nativeFloorDecades)
	{
		double expectedNaturalDrop = 0.0;
		if (!std::isfinite(detailMarginDecades) || detailMarginDecades < 0.0 ||
			!std::isfinite(nativeFloorDecades) || nativeFloorDecades < 0.0 ||
			!ExpectedNaturalDropDecades(frame, ratio, expectedNaturalDrop))
		{
			return false;
		}

		const double measuredFloor = MeasureTpdfTailFloor(frame, ratio);
		DitherDetailAboveInfo dinfo;
		(void)DitherAwareDetailAbove(frame, ratio, false, &dinfo, measuredFloor);
		if (!dinfo.valid || dinfo.atDitherFloor || !dinfo.hasRealDetailAbove)
			return false;

		double level = 0.0;
		const double rawD = DetailAbove(frame, ratio, &level);
		if (std::isinf(rawD) || !std::isfinite(rawD) || !std::isfinite(level))
			return false;
		if (std::isfinite(frame.quantisationFloor) && level < frame.quantisationFloor + nativeFloorDecades)
			return false;

		return rawD >= expectedNaturalDrop - detailMarginDecades;
	}

	bool PositiveDetailAboveWithRef(
		const FrameReading& frame,
		double ratio,
		double refDetail,
		double detailMarginDecades,
		double nativeFloorDecades)
	{
		double expectedNaturalDrop = 0.0;
		if (std::isinf(refDetail) || !std::isfinite(refDetail) ||
			!std::isfinite(detailMarginDecades) || detailMarginDecades < 0.0 ||
			!std::isfinite(nativeFloorDecades) || nativeFloorDecades < 0.0 ||
			!ExpectedNaturalDropDecades(frame, ratio, expectedNaturalDrop))
		{
			return false;
		}
		double level = 0.0;
		const double rawD = DetailAbove(frame, ratio, &level);
		if (std::isinf(rawD) || !std::isfinite(rawD) || !std::isfinite(level))
			return false;
		if (rawD < refDetail + detailMarginDecades)
			return false;
		if (rawD < expectedNaturalDrop - detailMarginDecades)
			return false;
		if (std::isfinite(frame.quantisationFloor) && level < frame.quantisationFloor + nativeFloorDecades)
			return false;

		const double measuredFloor = MeasureTpdfTailFloor(frame, ratio);
		DitherDetailAboveInfo dinfo;
		(void)DitherAwareDetailAbove(frame, ratio, false, &dinfo, measuredFloor);
		return dinfo.valid && !dinfo.atDitherFloor && dinfo.hasRealDetailAbove;
	}

	double CoherenceAtRate(const FrameReading& frame, double ratio)
	{
		const int n = static_cast<int>(frame.verticalCurve.size());
		if (n == 0 || frame.horizontalCurve.size() != frame.verticalCurve.size()) return 0.0;
		return (std::min)(CoherenceAt(frame.verticalCurve, ratio, n), CoherenceAt(frame.horizontalCurve, ratio, n));
	}

	bool PatternChange(const std::vector<double>& x, const std::vector<char>& flatX, const std::vector<double>& y,
		const std::vector<char>& flatY, double blackLevel, double noise, double& decorrelation, double& share, double* jump)
	{
		decorrelation = share = 0.0;
		if (jump) *jump = 0.0;
		if (x.size() != y.size()) return false;
		std::vector<double> a, b;
		for (size_t i = 0; i < x.size(); ++i)
		{
			if ((i < flatX.size() && flatX[i]) || (i < flatY.size() && flatY[i])) continue;
			a.push_back(x[i]);
			b.push_back(y[i]);
		}
		if (a.size() < 8) return false;
		const double count = static_cast<double>(a.size());
		double ma = 0.0, mb = 0.0;
		for (size_t i = 0; i < a.size(); ++i) { ma += a[i]; mb += b[i]; }
		ma /= count; mb /= count;
		double va = 0.0, vb = 0.0, cab = 0.0;
		for (size_t i = 0; i < a.size(); ++i)
		{
			va += (a[i] - ma) * (a[i] - ma);
			vb += (b[i] - mb) * (b[i] - mb);
			cab += (a[i] - ma) * (b[i] - mb);
		}
		va /= count; vb /= count; cab /= count;
		// No shape to compare (black, a flat frame): not judged.
		if (std::sqrt(va) <= noise || std::sqrt(vb) <= noise) return false;
		const double slope = cab / va;
		const double residual = std::sqrt((std::max)(0.0, vb - slope * cab));
		decorrelation = residual / std::sqrt(vb);
		const double level = (std::max)({ 0.5 * (ma + mb) - blackLevel, noise, 1e-6 });
		share = residual / level;
		if (jump) *jump = std::fabs(mb - ma) / level;
		return true;
	}

	double DistributionChange(const std::vector<double>& a, const std::vector<double>& b)
	{
		if (a.empty() || a.size() != b.size()) return -1.0;
		double d = 0.0;
		for (size_t i = 0; i < a.size(); ++i) d += std::fabs(a[i] - b[i]);
		return 0.5 * d;
	}

	int TileSize(double height, int maximum)
	{
		// 256 px at 2160 (the size the detector's thresholds were measured with).
		const double wanted = height * 256.0 / 2160.0;
		int size = 128;
		while (size * 2 <= maximum && std::fabs(std::log2(wanted / (size * 2.0))) < std::fabs(std::log2(wanted / size))) size *= 2;
		return (std::min)(maximum, size);
	}

	double SnapRatio(double ratio, int frameSize, int tile)
	{
		if (!(ratio > 0.0) || ratio >= 1.0 || frameSize <= 2 || tile <= 0) return ratio;
		const double size = ratio * frameSize;
		const double reach = kSnapBins * frameSize / tile;   // in lines (columns)
		auto gcd = [](int a, int b) { while (b) { const int r = a % b; a = b; b = r; } return a; };
		int best = -1, bestDenominator = 0;
		double bestDistance = 0.0;
		for (int lines = 2 * static_cast<int>(std::ceil((size - reach) * 0.5)); lines <= size + reach; lines += 2)
		{
			if (lines <= 0 || lines >= frameSize) continue;
			const int denominator = frameSize / gcd(lines, frameSize);
			const double distance = std::fabs(lines - size);
			if (best < 0 || denominator < bestDenominator || (denominator == bestDenominator && distance < bestDistance))
			{
				best = lines;
				bestDenominator = denominator;
				bestDistance = distance;
			}
		}
		if (best < 0)
		{
			// No even size within reach (a frame under ~1.3 tiles): the nearest even size.
			best = 2 * static_cast<int>(std::lround(size * 0.5));
			if (best <= 0 || best >= frameSize) return ratio;
		}
		return static_cast<double>(best) / frameSize;
	}

	double DetailAbove(const Spectrum& tile, double ratio, int axes, double* level)
	{
		return DetailAboveSpectra(tile.vertical, tile.horizontal, ratio, axes, level);
	}

	std::vector<TilePlace> PlaceTiles(double x0, double y0, double w, double h, int tile, bool dense, int* baseTiles)
	{
		std::vector<TilePlace> places;
		if (baseTiles) *baseTiles = 0;
		if (tile <= 0 || w <= 0.0 || h <= 0.0) return places;
		const int cols = (std::min)(4, static_cast<int>((w - 16.0) / tile));
		const int rows = (std::min)(2, static_cast<int>((h - 16.0) / tile));
		if (cols <= 0 || rows <= 0) return places;
		// A tile centred at `centre`, on the 16-px grid, inside [start, start + span).
		auto place = [tile](double start, double span, double centre) {
			const double o = std::floor((centre - tile / 2) / 16.0) * 16.0;
			const double lo = std::ceil(start / 16.0) * 16.0, hi = std::floor((start + span - tile) / 16.0) * 16.0;
			return static_cast<int>((std::max)(lo, (std::min)(hi, o)));
		};
		auto add = [&](double centreY, int c) {
			TilePlace p;
			p.x0 = place(x0, w, x0 + (c + 0.5) * w / cols);
			p.y0 = place(y0, h, centreY);
			p.centreX = static_cast<float>((p.x0 + tile * 0.5 - x0) / w);
			p.centreY = static_cast<float>((p.y0 + tile * 0.5 - y0) / h);
			places.push_back(p);
		};
		for (int r = 0; r < rows; ++r)
			for (int c = 0; c < cols; ++c) add(y0 + (r + 0.5) * h / rows, c);
		if (baseTiles) *baseTiles = static_cast<int>(places.size());
		// (Latch review 2026-10-17: with the tile a fraction of the height - TileSize - every picture
		// is about eight tiles high, so a 1080 picture, cropped or not, gets the dense grid too.)
		if (dense && rows == 2 && static_cast<int>((h - 16.0) / tile) >= 4)
			for (const double share : { 0.5, 0.875 })
				for (int c = 0; c < cols; ++c) add(y0 + share * h, c);
		return places;
	}

	void SetTileCentres(const std::vector<TilePlace>& places, Thresholds& thresholds)
	{
		thresholds.tileX.clear();
		thresholds.tileY.clear();
		for (const TilePlace& p : places) { thresholds.tileX.push_back(p.centreX); thresholds.tileY.push_back(p.centreY); }
	}

	FrameReading AxisFrame(const FrameReading& frame, bool vertical)
	{
		FrameReading axis = frame;
		axis.ratio = vertical ? frame.ratioV : frame.ratioH;
		const std::vector<double>& power = vertical ? frame.verticalPower : frame.horizontalPower;
		axis.verticalPower = power;
		axis.horizontalPower = power;
		return axis;
	}

	void Tracker::Reset()
	{
		Discontinuity("reset");
		cuts = 0;
		fadeBoundariesCompleted = 0;
		moments = flashes = coveredSteps = 0;
		ditherFloorStarved = 0;
		lastCutSeconds = -1.0;
		lastMomentSpan = 0.0;
		discontinuities = 0;
		lastReason.clear();
	}

	void Tracker::Discontinuity(const char* reason)
	{
		// Seek / skip, source or format change, signal loss, resync, a time
		// jump: the evidence belonged to what came before. Back to native and
		// start again (owner: robust disengagement).
		window.clear();
		declared = 1.0;
		haveLastNative = false;
		streak = 0;
		streakDetail.clear();
		renditionMode = false;
		declaredByRendition = false;
		raiseAgreeCount = 0;
		raisePendingRatio = 0.0;
		lastMean = -1.0;
		lastSignature = 0.0;
		lastSeconds = -1.0;
		evidence = 0.0;
		haveLast = false;
		lastPattern.clear();
		lastPatternFlat.clear();
		lastPatternSeconds = -1.0;
		cutJudge = CutJudge{};
		lastDistribution.clear();
		lastPatternSequence = 0;
		pending = Pending{};
		++discontinuities;
		lastReason = reason ? reason : "";
	}

	void Tracker::Update(const FrameReading& frame, double seconds, bool repeated)
	{
		Update(frame, seconds, repeated, 0, nullptr);
	}

	bool Tracker::Dark(const FrameReading& frame) const
	{
		if (settings.darkLevel <= 0.0) return false;
		double sum = 0.0;
		int count = 0;
		for (size_t i = 0; i < frame.pattern.size(); ++i)
			if (i >= frame.patternFlat.size() || !frame.patternFlat[i]) { sum += frame.pattern[i]; ++count; }
		if (count == 0) return false;
		return sum / count - frame.blackLevel < settings.darkLevel * (1.0 - frame.blackLevel);
	}

	void Tracker::ConfirmCut(double cutSeconds, double span)
	{
		++shot;
		++cuts;
		haveLastNative = false;
		streak = 0;
		streakDetail.clear();
		lastCutSpan = span;
		lastCutSeconds = cutSeconds;
		// A deferred confirmation: the frames analysed since the cut belong to the new shot.
		for (auto it = window.rbegin(); it != window.rend() && it->seconds >= cutSeconds - 1e-9; ++it)
			it->shot = shot;
	}

	void Tracker::NoteFadeBoundaryCompleted(double boundarySeconds)
	{
		++shot;
		++fadeBoundariesCompleted;
		haveLastNative = false;
		streak = 0;
		streakDetail.clear();
		cutJudge.motion = (std::max)(cutJudge.motion, settings.cutMotionAfterCut);
		for (auto it = window.rbegin(); it != window.rend() && it->seconds >= boundarySeconds - 1e-9; ++it)
			it->shot = shot;
	}

	void Tracker::KeepPattern(const FrameReading& frame, double seconds, uint64_t sequence)
	{
		lastPattern = frame.pattern;
		lastPatternFlat = frame.patternFlat;
		lastDistribution = frame.distribution;
		lastPatternSeconds = seconds;
		lastPatternSequence = sequence;
	}

	void Tracker::CutFixesStep(const FrameReading& frame, double seconds, uint64_t sequence, const EvidenceSource* look)
	{
		const Settings& s = settings;
		const double black = frame.blackLevel, noise = frame.noiseLevel;
		// A frame without a shape of its own (black, flat) or a dark one is not compared: the next
		// frame with a shape is judged against the last one (a fade through black between two shots is
		// a cut, a pass through a dark occluder inside a shot is not).
		double d0 = 0.0, s0 = 0.0;
		if (!PatternChange(frame.pattern, frame.patternFlat, frame.pattern, frame.patternFlat, black, noise, d0, s0) || Dark(frame))
			return;
		if (lastPattern.empty())
		{
			// The first shape of a stream: its motion is not known yet (as after a cut).
			cutJudge.motion = (std::max)(cutJudge.motion, s.cutMotionAfterCut);
			KeepPattern(frame, seconds, sequence);
			return;
		}
		const double dt = lastPatternSeconds >= 0.0 ? seconds - lastPatternSeconds : 0.0;
		// A candidate from the last step: confirmed or dropped with this frame.
		if (pending.active)
		{
			const Pending p = pending;
			pending = Pending{};
			bool decided = false, isCut = false, returned = false;
			if (look && *look && p.from != 0 && p.to > p.from)
			{
				// The look-ahead has seen the flash window since.
				const FrameEvidence again = (*look)(p.from, p.to);
				if (again.covered && !again.unresolved) { decided = true; isCut = again.cut; }
			}
			if (!decided)
			{
				double dr = 0.0, sr = 0.0, jr = 0.0;
				if (PatternChange(p.before, p.beforeFlat, frame.pattern, frame.patternFlat, black, noise, dr, sr, &jr))
					returned = !(CutRule(dr, jr, p.motionBefore, s) || NearRule(dr, jr, p.motionBefore, s));
				isCut = !returned;
				if (isCut && p.nearMiss)
				{
					// Shot / reverse-shot: the new shape persists.
					double ds = 0.0, ss = 0.0;
					isCut = PatternChange(p.candidate, p.candidateFlat, frame.pattern, frame.patternFlat, black, noise, ds, ss) &&
						ds <= (std::max)(s.nearStable, p.motionBefore + s.cutMotionMargin - 0.1);
				}
			}
			if (isCut) ConfirmCut(p.seconds, p.span);
			else
			{
				++flashes;
				cutJudge.motion = p.motionBefore;
			}
			if (returned)
			{
				// Back to the shape before the flash: this step is the flash's end, not judged.
				KeepPattern(frame, seconds, sequence);
				return;
			}
		}
		double decorrelation = 0.0, share = 0.0, jump = 0.0;
		if (!PatternChange(lastPattern, lastPatternFlat, frame.pattern, frame.patternFlat, black, noise, decorrelation, share, &jump))
		{
			KeepPattern(frame, seconds, sequence);
			return;
		}
		const double moved = DistributionChange(lastDistribution, frame.distribution);
		// P16: an unmeasurable distribution (coding evidence not acquired) is UNKNOWN, never "moved": the old reading of an empty
		// distribution (moved < 0 counts as moved) would silently flip the latch's cut rule whenever the product is missing.
		const bool distributionUnknown = frame.distributionUnavailable;
		if (distributionUnknown) ++distributionUnavailableSteps;
		const bool distributionMoved = !distributionUnknown && (moved < 0.0 || moved >= s.distributionMinimum);
		FrameEvidence ev;
		bool covered = false;
		if (look && *look && sequence != 0 && lastPatternSequence != 0 && sequence > lastPatternSequence)
		{
			ev = (*look)(lastPatternSequence, sequence);
			covered = ev.covered;
		}
		const double motionBefore = cutJudge.motion;
		bool strong = false, nearMiss = false, fadeBoundaryConfirmed = false;
		if (covered)
		{
			++coveredSteps;
			strong = distributionMoved && ev.cut &&
				((decorrelation >= s.cutDecorrelation && jump >= s.cutJump) || decorrelation >= s.coveredAlone);
			fadeBoundaryConfirmed = !strong && !ev.cut && ev.fadeBoundaryCompleted &&
				(decorrelation >= s.cutDecorrelation || distributionMoved);
		}
		else
		{
			strong = distributionMoved && CutRule(decorrelation, jump, motionBefore, s);
			nearMiss = distributionMoved && !strong && (!distributionUnknown && (moved < 0.0 || moved >= s.nearDistributionMinimum)) &&
				NearRule(decorrelation, jump, motionBefore, s);
		}
		if (fadeBoundaryConfirmed)
		{
			NoteFadeBoundaryCompleted(seconds);
		}
		else if (strong || nearMiss)
		{
			cutJudge.motion = (std::max)(cutJudge.motion, s.cutMotionAfterCut);
			if (strong)
			{
				++moments;
				lastMomentSpan = dt;
			}
			if (covered && !ev.unresolved)
				ConfirmCut(seconds, dt);
			else
			{
				pending.active = true;
				pending.nearMiss = nearMiss;
				pending.before = lastPattern;
				pending.beforeFlat = lastPatternFlat;
				pending.candidate = frame.pattern;
				pending.candidateFlat = frame.patternFlat;
				pending.seconds = seconds;
				pending.span = dt;
				pending.motionBefore = motionBefore;
				pending.from = covered ? lastPatternSequence : 0;
				pending.to = covered ? sequence : 0;
			}
		}
		else
		{
			const double a = OnePole::AlphaFor((std::max)(0.0, dt), s.cutMotionSeconds, OnePole::DtRule::AsGiven);
			cutJudge.motion += a * (decorrelation - cutJudge.motion);
		}
		KeepPattern(frame, seconds, sequence);
	}

	void Tracker::Update(const FrameReading& frame, double seconds, bool repeated, uint64_t sequence, const EvidenceSource* look)
	{
		// Time running backwards or a gap with no frames: a discontinuity the
		// caller may not have reported (a skip, a pause on the source side).
		if (lastSeconds >= 0.0 && (seconds < lastSeconds || seconds - lastSeconds > settings.maximumGapSeconds))
			Discontinuity(seconds < lastSeconds ? "time went backwards" : "gap");
		// A repeated frame (pause, a repeated cadence frame, a frozen source)
		// is no new evidence and no time.
		if (repeated || (haveLast && frame.tiles > 0 && std::fabs(frame.signature - lastSignature) < 1e-9 && std::fabs(frame.mean - lastMean) < 1e-9))
		{
			lastSeconds = seconds;
			return;
		}
		const double dt = lastSeconds >= 0.0 ? seconds - lastSeconds : 0.0;
		lastSeconds = seconds;
		if (frame.tiles > 0)
		{
			bool cut = false;
			if (settings.latchFixes && settings.cutFixes)
				CutFixesStep(frame, seconds, sequence, look);   // confirms its cuts itself (ConfirmCut)
			else if (settings.latchFixes)
			{
				// Latch fixes: a cut is a change of shape, compared with the last frame that had one
				// (so a fade through black between two shots is a cut, a fade within a shot is not).
				double decorrelation = 0.0, share = 0.0, jump = 0.0;
				if (PatternChange(lastPattern, lastPatternFlat, frame.pattern, frame.patternFlat, frame.blackLevel, frame.noiseLevel, decorrelation, share, &jump))
				{
					cut = cutJudge.Judge(decorrelation, jump, lastPatternSeconds >= 0.0 ? seconds - lastPatternSeconds : 0.0, settings);
					if (cut) lastCutSpan = lastPatternSeconds >= 0.0 ? seconds - lastPatternSeconds : 0.0;
					lastPattern = frame.pattern;
					lastPatternFlat = frame.patternFlat;
					lastPatternSeconds = seconds;
				}
				else
				{
					// No comparison: keep this pattern when it has a shape of its own.
					double d = 0.0, sh = 0.0;
					if (PatternChange(frame.pattern, frame.patternFlat, frame.pattern, frame.patternFlat, frame.blackLevel, frame.noiseLevel, d, sh))
					{
						// Real-footage suite 2026-10-18: the first shape of a stream (its start, or after a
						// discontinuity) begins a shot whose motion is not known yet - as after a cut, it is
						// taken as at least cutMotionAfterCut until its own frames bring the level down. From
						// zero, the opening seconds of any moving shot read as cuts (a long take counted
						// three shots by 1.5 s, which met minimumShots and declared a reading at once).
						if (lastPattern.empty())
							cutJudge.motion = (std::max)(cutJudge.motion, settings.cutMotionAfterCut);
						lastPattern = frame.pattern;
						lastPatternFlat = frame.patternFlat;
						lastPatternSeconds = seconds;
					}
				}
			}
			else
			{
				cut = haveLast && std::fabs(frame.mean - lastMean) > settings.cutLevel;
				if (cut) lastCutSpan = dt;
			}
			if (cut)
			{
				++shot; ++cuts; haveLastNative = false; streak = 0; streakDetail.clear();
				++moments;
				lastMomentSpan = lastCutSpan;
				lastCutSeconds = seconds;
			}
			lastMean = frame.mean;
			lastSignature = frame.signature;
			haveLast = true;
		}
		while (!window.empty() && seconds - window.front().seconds > settings.windowSeconds)
		{
			evidence -= window.front().dt;
			window.pop_front();
		}
		if (window.empty()) evidence = 0.0;
		if (!frame.informative()) return;
		const double ratio = frame.ratio >= settings.nativeAbove ? 1.0 : frame.ratio;
		// N2 (SID train r2): the consensus holds an upscaled source with confident chain evidence. A native-looking frame is then no
		// evidence that clears the window or the declaration: it is left out (counted), exactly like a starved frame, and nothing about
		// the shot / cut bookkeeping above changes. Never set in Off / Shadow, so the original behaviour is untouched.
		if (ratio >= 1.0 && chainContradictsNative)
		{
			++chainHeld;
			return;
		}
		// Variable bitrate (owner 2026-10-16): native needs detail above the rate in
		// question - the declared one, else the lower one the window is gathering.
		// A mixed screen (ReadFrame's guard found native UI tiles) is native detail by itself:
		// its averaged spectra hold the video, not the UI that made it native.
		if (ratio >= 1.0 && !frame.mixed)
		{
			const double inQuestion = declared < 1.0 ? declared : Candidate();
			// Latch fixes: level-aware - detail above the rate that is no more than the rounding noise
			// of the picture's bit depth (a dark or low-contrast frame) is no evidence either way.
			const bool dark = frame.contrast <= 0.0 || frame.contrast < settings.nativeFloorContrast;
			if (settings.latchFixes && inQuestion < 1.0 && dark)
			{
				double level = 0.0;
				const double d = DetailAbove(frame, inQuestion, &level);
				if (!std::isinf(d) && level < frame.quantisationFloor + settings.nativeFloorDecades)
				{
					++starved;
					++floorStarved;
					return;
				}
			}
			// Stage S3 (EXP-8BIT SHOULD-2 / M8, default OFF): treat above-Nyquist power within lineGateFactor^2
			// of max(uniform floor, measured white TPDF tail floor) as starved; never assume TPDF unconditionally.
			if (settings.ditherFloorDetailAbove && inQuestion < 1.0)
			{
				const double measuredFloor = MeasureTpdfTailFloor(frame, inQuestion);
				DitherDetailAboveInfo dinfo;
				DitherAwareDetailAbove(frame, inQuestion, false, &dinfo, measuredFloor);
				if (dinfo.valid && dinfo.atDitherFloor)
				{
					// SID fix M7 (guardrail 1): dropping native-reading frames leaves upscaled readings to dominate the window; with no
					// calibrated native null for this statistic the frame is only counted (DitherFloorStarved) and stays in the window.
					++ditherFloorStarved;
					if (SourceIdentity::Chain::Gates::kDitherFloorNullCalibrated)
					{
						++starved;
						return;
					}
				}
			}
			const double reference = inQuestion < 1.0 ? ReferenceDetail(inQuestion) : std::numeric_limits<double>::infinity();
			if (!std::isinf(reference) && DetailAbove(frame, inQuestion) < reference + settings.detailMarginDecades)
			{
				++starved;
				return;
			}
		}
		// Evidence time counts only between informative, changing frames.
		const double step = window.empty() ? 0.0 : (std::min)(dt, settings.maximumGapSeconds);
		// F12: the rendition-change event (see Settings).
		if (ratio >= 1.0)
		{
			lastNative = frame;
			// A mixed screen is not the stream's native rendition (F12 compares against that).
			haveLastNative = !frame.verticalPower.empty() && !frame.mixed;
			lastNativeShot = shot;
			streak = 0;
			streakDetail.clear();
			if (settings.latchFixes)
			{
				// Latch fixes: native evidence ends the lower one - the window starts again after it
				// (the standard, minimumShots and minimumSeconds, from the readings since), instead of
				// holding re-engagement for windowSeconds. A mixed screen's frames go with it.
				window.clear();
				evidence = 0.0;
				renditionMode = false;
				raiseAgreeCount = 0;
				raisePendingRatio = 0.0;
				if (declared < 1.0)
				{
					declared = 1.0;
					declaredByRendition = false;
				}
				return;
			}
		}
		else
		{
			if (streak == 0 || std::fabs(ratio - streakRatio) > settings.tolerance || shot != lastNativeShot)
			{
				streak = 0;
				streakDetail.clear();
				streakRatio = ratio;
				streakStart = seconds;
			}
			++streak;
			const double d = DetailAbove(frame, ratio);
			if (!std::isinf(d)) streakDetail.push_back(d);
			const bool streakLong = settings.latchFixes
				? seconds - streakStart >= settings.renditionStreakSeconds - 1e-6 && streakDetail.size() >= 3
				: streak >= settings.renditionFrames && streakDetail.size() >= static_cast<size_t>(settings.renditionFrames);
			if (streakLong && haveLastNative && shot == lastNativeShot && !renditionMode &&
				declared >= 1.0)
			{
				assert(!streakDetail.empty());   // renditionFrames <= 0 would reach here empty (plan (d): assert, no fallback)
				const double streakMedian = RobustStats::Median(streakDetail, RobustStats::MedianRule::Upper);
				const double before = DetailAbove(lastNative, streakRatio);
				if (!std::isinf(before) && before - streakMedian >= settings.renditionDetailDrop)
				{
					// The older (native) evidence belonged to the other rendition.
					while (!window.empty() && window.front().seconds < streakStart) window.pop_front();
					evidence = 0.0;
					for (const Sample& s : window) evidence += s.dt;
					renditionMode = true;
					++renditionChanges;
				}
			}
		}
		const double detail = ratio < 1.0 ? DetailAbove(frame, ratio) : std::numeric_limits<double>::infinity();
		// Detail above the declared cutoff: raise to native at once (bias to native).
		// F36: for a non-native raise (< nativeAbove), require 2 agreeing higher readings (or a 3rd
		// consecutive higher non-native reading when values alternate) before confirming it, and do
		// not push unconfirmed spikes into window/evidence before confirmation.
		if (ratio > declared + settings.tolerance)
		{
			if (ratio >= settings.nativeAbove)
			{
				window.push_back({ seconds, ratio, shot, step, detail });
				evidence += step;
				declared = ratio;
				renditionMode = false;
				declaredByRendition = false;
				raiseAgreeCount = 0;
				raisePendingRatio = 0.0;
				return;
			}
			if (raiseAgreeCount > 0 && std::fabs(ratio - raisePendingRatio) <= settings.tolerance)
			{
				const double confirmed = (std::max)(declared, (std::min)(ratio, raisePendingRatio));
				// L5: compute DetailAbove at the confirmed lower-bound ratio when it differs from the raw reading.
				const double confirmedDetail = (confirmed != ratio)
					? (confirmed < 1.0 ? DetailAbove(frame, confirmed) : std::numeric_limits<double>::infinity())
					: detail;
				window.push_back({ seconds, confirmed, shot, step, confirmedDetail });
				evidence += step;
				declared = confirmed;
				renditionMode = false;
				declaredByRendition = false;
				raiseAgreeCount = 0;
				raisePendingRatio = 0.0;
				return;
			}
			if (raiseAgreeCount >= 2)
			{
				// Alternating higher non-native readings (e.g. 0.67 -> 0.75 -> 0.80): 3 consecutive
				// readings above declared + tolerance confirm the conservative lower bound without stalling.
				const double confirmed = (std::max)(declared, (std::min)(ratio, raisePendingRatio));
				// L5: compute DetailAbove at the confirmed lower-bound ratio when it differs from the raw reading.
				const double confirmedDetail = (confirmed != ratio)
					? (confirmed < 1.0 ? DetailAbove(frame, confirmed) : std::numeric_limits<double>::infinity())
					: detail;
				window.push_back({ seconds, confirmed, shot, step, confirmedDetail });
				evidence += step;
				declared = confirmed;
				renditionMode = false;
				declaredByRendition = false;
				raiseAgreeCount = 0;
				raisePendingRatio = 0.0;
				return;
			}
			// L5: intentionally drop unconfirmed step dt (not pushed into window/evidence) so isolated
			// transient spikes never inflate the evidence window or trigger premature downward switches.
			if (raiseAgreeCount == 0)
				raisePendingRatio = ratio;
			else
				raisePendingRatio = (std::min)(raisePendingRatio, ratio);
			++raiseAgreeCount;
			return;
		}
		window.push_back({ seconds, ratio, shot, step, detail });
		evidence += step;
		raiseAgreeCount = 0;
		raisePendingRatio = 0.0;
		// F12: after a rendition change, time only (a mid-shot switch has no shots).
		if (renditionMode)
		{
			const double candidate = Candidate();
			if (candidate < declared - settings.tolerance && EvidenceSeconds() >= settings.renditionSeconds)
			{
				declared = candidate;
				renditionMode = false;
				declaredByRendition = true;
			}
			return;
		}
		// Lower only when the whole window - several shots, a sustained time -
		// stays below the declared cutoff.
		const double candidate = Candidate();
		// Latch fixes (owner 2026-10-17): the shots OR the time, whichever comes first - the tiles are
		// independent readings, so one long shot can confirm on its own.
		// Cut fixes (R3-2): the shots also need part of the time, so a burst of fast cuts on a few
		// stray readings of native footage does not declare.
		// F170 (Owner rule: 10 s, or 3 shots with at least 5 s): keep one authoritative rule matching UI text.
		const double shotSeconds = settings.shotEvidenceShare * settings.minimumSeconds;
		const bool enough = settings.latchFixes
			? (Shots() >= settings.minimumShots && EvidenceSeconds() >= shotSeconds - 1e-9) || EvidenceSeconds() >= settings.minimumSeconds
			: Shots() >= settings.minimumShots && EvidenceSeconds() >= settings.minimumSeconds;
		if (candidate < declared - settings.tolerance && enough)
		{
			declared = candidate;
			declaredByRendition = false;
		}
	}

	double Tracker::Candidate() const
	{
		if (window.empty())
			return 1.0;
		// S4 (F36): exclude unconfirmed single non-native readings from Candidate() so a stray higher
		// reading before initial declaration cannot be declared and stick for up to windowSeconds (120 s).
		// Native readings (>= nativeAbove) always count immediately (conservative bias to native).
		// Any non-native reading requires at least 2 supporting samples in the window within
		// settings.tolerance (symmetric agreement) to confirm it.
		double ratio = 0.0;
		bool anyConfirmed = false;
		for (const Sample& s : window)
		{
			if (s.ratio >= settings.nativeAbove)
				return s.ratio;
			int support = 0;
			for (const Sample& other : window)
			{
				if (std::fabs(other.ratio - s.ratio) <= settings.tolerance)
				{
					if (++support >= 2)
						break;
				}
			}
			if (support >= 2)
			{
				ratio = (std::max)(ratio, s.ratio);
				anyConfirmed = true;
			}
		}
		return anyConfirmed ? ratio : 1.0;
	}

	bool Tracker::HasLowerInWindow() const
	{
		for (const Sample& s : window)
		{
			if (s.ratio < settings.nativeAbove)
				return true;
		}
		return false;
	}

	double Tracker::ReferenceDetail(double ratio) const
	{
		std::vector<double> levels;
		for (const Sample& s : window)
			if (s.ratio < 1.0 && std::fabs(s.ratio - ratio) <= settings.tolerance && !std::isinf(s.detail)) levels.push_back(s.detail);
		if (levels.empty()) return std::numeric_limits<double>::infinity();
		return RobustStats::Median(std::move(levels), RobustStats::MedianRule::Upper);
	}

	int Tracker::Shots() const
	{
		return window.empty() ? 0 : static_cast<int>(window.back().shot - window.front().shot) + 1;
	}

	double Tracker::EvidenceSeconds() const
	{
		return evidence;
	}

	int Tracker::Height(int nativeHeight) const
	{
		if (declared >= 1.0 || nativeHeight <= 0) return nativeHeight;
		return 2 * static_cast<int>(std::lround(declared * nativeHeight * 0.5));
	}

	namespace
	{
		// The per-frame rule: the shape-aware cut at the per-frame motion level, the alone path at
		// max(frameAlone, motion + frameAloneMargin) (consecutive frames barely decorrelate inside a
		// shot, so the floor is lower than at the 0.5 s spacing; fast close motion raises the motion).
		bool FrameRule(double decorrelation, double jump, double motion, const Tracker::Settings& s)
		{
			return (decorrelation >= (std::max)(s.frameDecorrelation, motion + s.cutMotionMargin) && jump >= s.cutJump) ||
				decorrelation >= (std::max)(s.frameAlone, motion + s.frameAloneMargin);
		}
	}

	FrameCutJudge::~FrameCutJudge()
	{
		if (periodNotice.InFallback())
			GeneralRate::NoteFallback(periodNotice, true, "frame cut judge period", 0.0);
	}

	void FrameCutJudge::Reset()
	{
		last.clear();
		motion = 0.0;
		started = false;
		darkSinceLast = false;
		candidates.clear();
		runs.clear();
		decorrelations.clear();
		if (periodNotice.InFallback())
			GeneralRate::NoteFallback(periodNotice, true, "frame cut judge period", 0.0);
	}

	void FrameCutJudge::Seen(uint64_t sequence)
	{
		if (!runs.empty() && sequence > runs.back().second && sequence - runs.back().second <= kMaximumSequenceGap)
			runs.back().second = sequence;
		else if (runs.empty() || sequence > runs.back().second)
			runs.push_back({ sequence, sequence });
		// About a minute of frames at any rate in use is plenty for the tracker's steps.
		const uint64_t keep = 4096;
		while (runs.size() > 64 || (!runs.empty() && sequence - runs.front().second > keep)) runs.pop_front();
		while (!candidates.empty() && sequence - candidates.front().sequence > keep) candidates.pop_front();
		while (!decorrelations.empty() && sequence - decorrelations.front().first > keep) decorrelations.pop_front();
	}

	bool FrameCutJudge::Frame(uint64_t sequence, const std::vector<double>& pattern, double blackLevel, double noise,
		double secondsPerFrame, const Tracker::Settings& s)
	{
		if (!runs.empty() && sequence <= runs.back().second) return false;   // seen already
		Seen(sequence);
		if (pattern.empty()) return false;
		// SR-7: an unmeasured period is assumed (24 Hz) and reported through GeneralRate (the "rate assumed" status), not silent.
		const bool periodMeasured = GeneralRate::NoteFallback(periodNotice, secondsPerFrame > 0.0 && secondsPerFrame < 1.0,
			"frame cut judge period", 24.0); // GENERAL-REF: fallback rate when period is unmeasured (reported via GeneralRate::NoteFallback)
		const double per = periodMeasured ? secondsPerFrame : 1.0 / 24.0; // GENERAL-REF: fallback period matching GeneralRate::NoteFallback above
		double sum = 0.0;
		for (double v : pattern) sum += v;
		// A dark frame is not compared (as the tracker's Dark).
		if (s.darkLevel > 0.0 && sum / pattern.size() - blackLevel < s.darkLevel * (1.0 - blackLevel))
		{
			if (!last.empty()) darkSinceLast = true;
			// A candidate whose flash window runs into darkness was the picture going dark (a fade, an
			// occluder): not a cut there - the frame after the darkness is judged against the shape before it.
			// (The oldest such candidate restores the shape and the motion level from before them all.)
			bool restored = false;
			for (Candidate& c : candidates)
			{
				if (c.cancelled || c.confirmed) continue;
				c.cancelled = true;
				if (!restored) { motion = c.motionBefore; last = c.before; restored = true; }
				c.before.clear();
			}
			return false;
		}
		const std::vector<char> none(pattern.size(), 0);
		// Pending candidates: past the window = a cut; back to the shape before = a flash.
		bool returned = false;
		for (Candidate& c : candidates)
		{
			if (c.cancelled || c.confirmed) continue;
			if (sequence > c.deadline) { c.confirmed = true; c.before.clear(); continue; }
			double dr = 0.0, sr = 0.0, jr = 0.0;
			if (PatternChange(c.before, none, pattern, none, blackLevel, noise, dr, sr, &jr) && !Tracker::CutRule(dr, jr, c.motionBefore, s))
			{
				c.cancelled = true;
				c.before.clear();
				if (!returned) motion = c.motionBefore;   // the oldest returned candidate's level
				returned = true;
			}
		}
		if (returned)
		{
			last = pattern;   // the flash's frames are not compared with what follows
			darkSinceLast = false;
			return false;
		}
		double decorrelation = 0.0, share = 0.0, jump = 0.0;
		if (!last.empty() && PatternChange(last, none, pattern, none, blackLevel, noise, decorrelation, share, &jump))
		{
			decorrelations.push_back({ sequence, decorrelation });
			const bool acrossDark = darkSinceLast;
			darkSinceLast = false;
			const bool cut = acrossDark ? decorrelation >= (std::max)(s.frameAlone, motion + s.frameAloneMargin) :
				FrameRule(decorrelation, jump, motion, s);
			if (cut)
			{
				Candidate c;
				c.sequence = sequence;
				c.decorrelation = decorrelation;
				c.motionBefore = motion;
				c.before = last;
				const uint64_t window = s.frameFlashSeconds > 0.0 ? static_cast<uint64_t>(std::ceil(s.frameFlashSeconds / per - 1e-9)) : 0;
				c.deadline = sequence + window;
				c.confirmed = window == 0;
				if (c.confirmed) c.before.clear();
				candidates.push_back(std::move(c));
				motion = (std::max)(motion, s.cutMotionAfterCut);
				last = pattern;
				return true;
			}
			const double a = OnePole::AlphaFor(per, s.cutMotionSeconds, OnePole::DtRule::AsGiven);
			motion += a * (decorrelation - motion);
			last = pattern;
			return false;
		}
		double d = 0.0, sh = 0.0;
		if (PatternChange(pattern, none, pattern, none, blackLevel, noise, d, sh)) { last = pattern; started = true; darkSinceLast = false; }
		return false;
	}

	FrameEvidence FrameCutJudge::Evidence(uint64_t from, uint64_t to) const
	{
		FrameEvidence e;
		if (to <= from || runs.empty()) return e;
		for (const auto& r : runs)
			if (r.first <= from && r.second >= to) { e.covered = true; break; }
		if (!e.covered) return e;
		const uint64_t newest = runs.back().second;
		int pendingCuts = 0, cuts = 0;
		for (const Candidate& c : candidates)
		{
			if (c.sequence <= from || c.sequence > to || c.cancelled) continue;
			if (c.confirmed || newest > c.deadline) ++cuts;
			else ++pendingCuts;
		}
		e.cut = cuts + pendingCuts > 0;
		e.unresolved = e.cut && cuts == 0;
		for (const auto& d : decorrelations)
			if (d.first > from && d.first <= to) e.maximumDecorrelation = (std::max)(e.maximumDecorrelation, d.second);
		return e;
	}

	bool FrameCutJudge::Cancelled(uint64_t sequence) const
	{
		for (const Candidate& c : candidates)
			if (c.sequence == sequence) return c.cancelled;
		return false;
	}

	std::string Describe(double ratio, int nativeHeight)
	{
		if (ratio >= 1.0 || nativeHeight <= 0) return "native";
		char text[64];
		snprintf(text, sizeof(text), "~%d (%.2f)", 2 * static_cast<int>(std::lround(ratio * nativeHeight * 0.5)), ratio);
		return text;
	}
}
