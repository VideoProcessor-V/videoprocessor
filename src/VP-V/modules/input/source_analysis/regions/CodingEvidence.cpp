// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P16 kCodingEvidence: see CodingEvidence.h. MeasureTile, GridBlockiness, BandEdgeBlock, EffectiveBitsOf and ReduceFrame are MOVED
// verbatim from SourceResolutionDetector.cpp (provenance: VP-V r2/job1-base f61d18823, Spectrum coding fields; hunt 2 M2/M3).
#include "pch.h"
#include "CodingEvidence.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <utility>
#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/RingContract.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>

namespace VpUnit
{
namespace CodingEvidence
{
	namespace
	{
		struct MeasureScratch
		{
			std::vector<int> c;
			std::vector<double> stepsH;
			std::vector<double> stepsV;
			std::vector<double> stairScratch;
		};

		struct GridScratch
		{
			std::vector<int> binIdx;
			std::vector<int> binCount;
			std::vector<int> binOffset;
			std::vector<int> binCursor;
			std::vector<double> binData;
			std::vector<double> m;
			std::vector<double> ex;
			std::vector<char> ok;
			std::vector<double> valid;
		};
	}

	TileMeasure MeasureTile(const float* luma, int stride, int n, int codeMaximum)
	{
		TileMeasure out;
		// Spec 1b / 2d on the tile's own codes (the tile sits on the frame's
		// 16-pixel grid, so block boundaries fall at 7 mod 8 / 15 mod 16).
		const int codes = (std::max)(1, codeMaximum);
		out.histogram.assign(static_cast<size_t>(codes) + 1, 0u);
		out.flatHistogram.assign(static_cast<size_t>(codes) + 1, 0u);
		if (n <= 0)
			return out;
		// W21-2 (R1/R2): the step-derived constants below are written in axis (10-bit) codes; a deeper signal has `axisScale` native codes per
		// axis code (4 at 12 bits), so a quarter-code floor, a 2-code minimum band step and an 8-code maximum band step keep their axis meaning.
		// Exactly 1 at 10 bits and below: 10-bit and 8-bit results are unchanged by construction.
		const int axisScale = codes >= static_cast<int>(Vpv::AnalysisDomain::kAxisMax)
			? (std::max)(1, static_cast<int>(Vpv::AnalysisDomain::NativeCodesPerAxisCode(static_cast<uint32_t>(codes)))) : 1;
		static thread_local MeasureScratch scratch;
		scratch.c.resize(static_cast<size_t>(n) * static_cast<size_t>(n));
		int* const c = scratch.c.data();
		unsigned* const hist = out.histogram.data();
		for (int y = 0; y < n; ++y)
		{
			const float* const lumaRow = luma + static_cast<size_t>(y) * static_cast<size_t>(stride);
			int* const cRow = c + static_cast<size_t>(y) * static_cast<size_t>(n);
			for (int x = 0; x < n; ++x)
			{
				const float raw = std::isfinite(lumaRow[x]) ? (std::max)(0.0f, (std::min)(1.0f, lumaRow[x])) : 0.0f;
				const int v = (std::min)(codes, (std::max)(0, static_cast<int>(std::lround(raw * codes))));
				cRow[x] = v;
				++hist[static_cast<size_t>(v)];
			}
		}

		// Blocking: mean absolute step at each position within the 8 and 16
		// pixel periods, both axes; the boundary step against the others.
		// Fused with the per-position step sums for GridBlockiness / staircase (identical traversal order).
		const size_t n1 = static_cast<size_t>(n - 1);
		scratch.stepsH.assign(n1, 0.0);
		scratch.stepsV.assign(n1, 0.0);
		double* const stepsH = scratch.stepsH.data();
		double* const stepsV = scratch.stepsV.data();
		double signedH = 0.0, signedV = 0.0;
		double g8[8] = {}, g16[16] = {};
		double count8[8] = {}, count16[16] = {};
		for (int y = 0; y < n; ++y)
		{
			const size_t rowOff = static_cast<size_t>(y) * static_cast<size_t>(n);
			for (int x = 0; x + 1 < n; ++x)
			{
				const int dh = c[rowOff + static_cast<size_t>(x) + 1] - c[rowOff + static_cast<size_t>(x)];
				const int dv = c[static_cast<size_t>(x + 1) * static_cast<size_t>(n) + static_cast<size_t>(y)]
					- c[static_cast<size_t>(x) * static_cast<size_t>(n) + static_cast<size_t>(y)];
				const double h = static_cast<double>(std::abs(dh));
				const double v = static_cast<double>(std::abs(dv));
				const double hv = h + v;
				g8[x % 8] += hv; count8[x % 8] += 2;
				g16[x % 16] += hv; count16[x % 16] += 2;
				stepsH[static_cast<size_t>(x)] += h;
				stepsV[static_cast<size_t>(x)] += v;
				signedH += dh;
				signedV += dv;
			}
		}
		double inner8 = 0.0, inner16 = 0.0;
		for (int p = 0; p < 7; ++p) inner8 += g8[p] / (std::max)(1.0, count8[p]);
		inner8 /= 7.0;
		for (int p = 0; p < 15; ++p) if (p != 7) inner16 += g16[p] / (std::max)(1.0, count16[p]);
		inner16 /= 14.0;
		const double edge8 = g8[7] / (std::max)(1.0, count8[7]), edge16 = g16[15] / (std::max)(1.0, count16[15]);
		const double floor = 0.25 * axisScale;   // a quarter axis code: a near-flat tile is not 'blocked' by one stray step
		out.blockiness = (std::max)((edge8 + floor) / (inner8 + floor), (edge16 + floor) / (inner16 + floor));
		out.gradient = inner8;

		// Banding + Hunt 2 M2/M3 robust readings fused into one 8x8 block pass.
		// One step (up to 8 codes: 7-bit in 10). Planner G17 (2026-10-16): in a 10-bit (or
		// deeper) signal a one-code step is a gentle gradient, invisible - not a band; a
		// band is at least two codes (8-bit content shows four, coarse coding more).
		const int minimumStep = codes >= static_cast<int>(Vpv::AnalysisDomain::kAxisMax) ? 2 * axisScale : 1;
		const int maximumStep = 8 * axisScale;
		const int signalBits = (std::max)(1, static_cast<int>(std::lround(std::log2(codes + 1.0))));
		const int flatRange = 1 << (std::max)(0, signalBits - 5);              // 32 codes at 10 bits, 8 at 8
		// One depth law with MeasureTile's axisScale: at >= 10 bits a band is 2..8 AXIS codes (axisScale native codes each); below, the 7-bit step.
		const bool axisDepth = signalBits >= Vpv::AnalysisDomain::kAxisBits;
		const int bandMaximum = axisDepth ? 8 * axisScale : (std::max)(2, 1 << (std::max)(0, signalBits - 7));   // one 7-bit step
		const int bandMinimum = axisDepth ? 2 * axisScale : 1;                       // G17: a 1-code step at 10 bits is no band
		unsigned* const flatHist = out.flatHistogram.data();
		int blocks = 0, bandEdges = 0, flat = 0, robustEdges = 0;
		int block[64];
		for (int by = 0; by + 8 <= n; by += 8)
			for (int bx = 0; bx + 8 <= n; bx += 8)
			{
				int lo = codes, hi = 0;
				for (int y = 0; y < 8; ++y)
				{
					const int* const row = c + static_cast<size_t>(by + y) * static_cast<size_t>(n) + bx;
					int* const blkRow = block + y * 8;
					for (int x = 0; x < 8; ++x)
					{
						const int v = row[x];
						blkRow[x] = v;
						lo = (std::min)(lo, v);
						hi = (std::max)(hi, v);
					}
				}
				++blocks;
				if (hi == lo)
				{
					++flat;
				}
				else if (hi - lo <= maximumStep)
				{
					bool twoLevels = true;
					for (int i = 0; i < 64; ++i)
					{
						const int v = block[i];
						if (v != lo && v != hi) { twoLevels = false; break; }
					}
					if (twoLevels)
					{
						++flat;
						if (hi - lo >= minimumStep) ++bandEdges;
					}
				}
				if (hi - lo <= flatRange)
					for (int v : block) ++flatHist[static_cast<size_t>(v)];
				if (hi != lo && BandEdgeBlock(block, bandMinimum, bandMaximum)) ++robustEdges;
			}
		out.blocks = blocks;
		out.bandEdges = bandEdges;
		out.flatBlocks = flat;
		out.bandEdgesRobust = robustEdges;

		for (int x = 0; x + 1 < n; ++x) { stepsH[static_cast<size_t>(x)] /= n; stepsV[static_cast<size_t>(x)] /= n; }
		double periodH = 0.0, periodV = 0.0;
		const double gridH = GridBlockiness(scratch.stepsH, periodH, axisScale), gridV = GridBlockiness(scratch.stepsV, periodV, axisScale);
		// The stronger axis: a coded gradient shows its block edges only across the gradient
		// (hunt 2 lead sweep; the minimum of both axes missed 2x-upscaled grids). The
		// quantisation staircase of a slow gradient repeats at a fixed period too (a step every
		// 1 / slope px), but it is flat between its steps (the median step is zero) and every
		// step has the same sign; such an axis is bands (counted below), not blocking. Coded
		// gradients change between the edges, and flat coded blocks step both ways.
		auto staircase = [&](const std::vector<double>& steps, double signedSum) {
			double total = 0.0;
			for (double v : steps) total += v;
			if (total <= 0.0) return false;
			scratch.stairScratch.assign(steps.begin(), steps.end());
			const double median = RobustStats::MedianInPlace(scratch.stairScratch, RobustStats::MedianRule::Upper);
			const double meanStep = total / steps.size();
			const double coherence = std::fabs(signedSum) / (total * n);
			return median <= 0.1 * meanStep && coherence > 0.9;
		};
		const double usedH = staircase(scratch.stepsH, signedH) ? 1.0 : gridH;
		const double usedV = staircase(scratch.stepsV, signedV) ? 1.0 : gridV;
		out.blockinessRobust = (std::max)(usedH, usedV);
		out.blockPeriod = usedH >= usedV ? periodH : periodV;
		return out;
	}

	double GridBlockiness(const std::vector<double>& steps, double& period, int axisScale)
	{
		// A coding grid of block size b upscaled by 1 / r has its boundaries every b / r px
		// (8 px native, 16 px for 1080 -> 2160, 24 px for 720 -> 2160, 12 px for 1440 -> 2160):
		// no fixed period. Every period from 8 px to an eighth of the tile (at least eight
		// repeats, so the medians below resist single edges) is tried in quarter-pixel steps,
		// at every phase, with the boundary 1 to 3 px wide (an upscaler spreads it). Per
		// phase bin the median over the repeats; the grid's excess over the bins' median must
		// clear the best other phase's (texture is not periodic) and show in at least three
		// quarters of the repeats (one strong edge is not a grid). Natural texture reads
		// ~1.0-1.15, a coded picture far above (CPU model and tests).
		period = 0.0;
		const int n1 = static_cast<int>(steps.size());
		if (n1 <= 0)
			return 1.0;
		// S4-M4 / Rule 1: a quarter 10-bit axis code in native code units (0.25 at <= 10-bit, 1.0 at 12-bit), matching MeasureTile's floor.
		const double floorCodes = (std::max)(1, axisScale) / 4.0;   // as the earlier measure: a near-flat tile is not 'blocked'
		double best = 1.0;
		static thread_local GridScratch scratch;
		scratch.binIdx.resize(static_cast<size_t>(n1));
		scratch.binData.resize(static_cast<size_t>(n1));
		int* const binIdx = scratch.binIdx.data();
		double* const binData = scratch.binData.data();
		const double* const stepPtr = steps.data();
		for (double P = 8.0; P <= n1 / 8.0 + 1e-9; P += 0.25)
		{
			const int B = static_cast<int>(std::ceil(P - 1e-9));
			const size_t bu = static_cast<size_t>(B);
			scratch.binCount.assign(bu, 0);
			int* const binCount = scratch.binCount.data();
			for (int x = 0; x < n1; ++x)
			{
				const int b = (std::min)(B - 1, static_cast<int>(std::fmod(x + 0.5, P)));
				binIdx[x] = b;
				++binCount[b];
			}
			scratch.binOffset.resize(bu);
			scratch.binCursor.resize(bu);
			int* const binOffset = scratch.binOffset.data();
			int* const binCursor = scratch.binCursor.data();
			int runningOffset = 0;
			for (int b = 0; b < B; ++b)
			{
				binOffset[b] = runningOffset;
				binCursor[b] = runningOffset;
				runningOffset += binCount[b];
			}
			for (int x = 0; x < n1; ++x)
			{
				const int b = binIdx[x];
				binData[binCursor[b]++] = stepPtr[x];
			}
			scratch.m.assign(bu, 0.0);
			scratch.ok.assign(bu, 0);
			scratch.valid.clear();
			scratch.valid.reserve(bu);
			double* const m = scratch.m.data();
			char* const ok = scratch.ok.data();
			for (int b = 0; b < B; ++b)
			{
				const int cnt = binCount[b];
				if (cnt >= 6)
				{
					ok[b] = 1;
					double* const seg = binData + binOffset[b];
					std::sort(seg, seg + cnt);
					const size_t cn = static_cast<size_t>(cnt);
					m[b] = (cn % 2 == 1)
						? seg[cn / 2]
						: 0.5 * (seg[cn / 2 - 1] + seg[cn / 2]);
					scratch.valid.push_back(m[b]);
				}
			}
			if (scratch.valid.size() < 6) continue;
			const double inner = RobustStats::MedianInPlace(scratch.valid);
			scratch.ex.assign(bu, 0.0);
			double* const ex = scratch.ex.data();
			for (int b = 0; b < B; ++b)
				if (ok[b]) ex[b] = (std::max)(0.0, m[b] - inner);
			auto window = [&](int b, int W, double& sum) {
				sum = 0.0;
				for (int j = 0; j < W; ++j)
				{
					const int k = (b + j) % B;
					if (!ok[k]) return false;
					sum += ex[k];
				}
				return true;
			};
			for (int W = 1; W <= 3; ++W)
				for (int b = 0; b < B; ++b)
				{
					double win = 0.0;
					if (!window(b, W, win) || win <= 0.0) continue;
					// A narrow boundary: the bins either side hold at most half of it (an upscaler's
					// overshoot lobes sit beside a spread step; hunt 2 lead sweep, was a quarter).
					const double side = (std::max)(ex[(b - 1 + B) % B], ex[(b + W) % B]);
					if (side > 0.5 * win) continue;
					// Against the best other phase (no overlap).
					double other = 0.0;
					for (int b2 = 0; b2 < B; ++b2)
					{
						const int d = (std::min)((b2 - b + B) % B, (b - b2 + B) % B);
						double w2 = 0.0;
						if (d > W && window(b2, W, w2)) other = (std::max)(other, w2);
					}
					const double ratio = (inner + (std::max)(0.0, win - other) + floorCodes) / (inner + floorCodes);
					if (ratio <= best) continue;
					// In most repeats: each repeat's own excess over the window.
					int repeats = 0, strong = 0, last = INT_MIN;
					double sum = 0.0;
					for (int x = 0; x < n1; ++x)
					{
						const int bx = binIdx[x];
						const int d = (bx - b + B) % B;
						if (d >= W) continue;
						const int k = static_cast<int>(std::floor((x + 0.5 - b) / P));
						if (k != last)
						{
							if (last != INT_MIN) { ++repeats; strong += sum >= 0.5 * win; }
							last = k;
							sum = 0.0;
						}
						sum += stepPtr[x] - inner;
					}
					if (last != INT_MIN) { ++repeats; strong += sum >= 0.5 * win; }
					if (repeats < 6 || strong < 0.75 * repeats) continue;
					best = ratio;
					period = P;
				}
		}
		return best;
	}

	bool BandEdgeBlock(const int* v, int minimumStep, int maximumStep)
	{
		int lo = v[0], hi = v[0];
		for (int i = 1; i < 64; ++i) { lo = (std::min)(lo, v[i]); hi = (std::max)(hi, v[i]); }
		if (hi == lo || hi - lo > 3 * maximumStep) return false;
		// The two most frequent levels.
		int values[64], counts[64], distinct = 0;
		for (int i = 0; i < 64; ++i)
		{
			int k = 0;
			while (k < distinct && values[k] != v[i]) ++k;
			if (k == distinct) { values[distinct] = v[i]; counts[distinct] = 0; ++distinct; }
			++counts[k];
		}
		if (distinct < 2) return false;
		int first = 0, second = -1;
		for (int k = 1; k < distinct; ++k)
			if (counts[k] > counts[first] || (counts[k] == counts[first] && values[k] < values[first])) first = k;
		for (int k = 0; k < distinct; ++k)
			if (k != first && (second < 0 || counts[k] > counts[second] || (counts[k] == counts[second] && values[k] < values[second]))) second = k;
		const int a = (std::min)(values[first], values[second]), b = (std::max)(values[first], values[second]);
		const int step = b - a;
		if (step < minimumStep || step > maximumStep) return false;
		if (counts[first] + counts[second] < 0.6 * 64) return false;   // dominant: not a gradient
		const int tolerance = (std::max)(1, step / 4);                   // coding noise around the levels
		int inside = 0;
		for (int i = 0; i < 64; ++i) inside += v[i] >= a - tolerance && v[i] <= b + tolerance;
		if (inside < 0.85 * 64) return false;
		// Split along a line, not salt and pepper (grain between two codes).
		int cls[64], high = 0;
		for (int i = 0; i < 64; ++i) { cls[i] = 2 * v[i] > a + b; high += cls[i]; }
		if (high < 8 || 64 - high < 8) return false;
		int major[64];
		for (int y = 0; y < 8; ++y)
			for (int x = 0; x < 8; ++x)
			{
				int s = 0;
				for (int dy = -1; dy <= 1; ++dy)
					for (int dx = -1; dx <= 1; ++dx)
						s += cls[(std::min)(7, (std::max)(0, y + dy)) * 8 + (std::min)(7, (std::max)(0, x + dx))];
				major[y * 8 + x] = s >= 5;
			}
		int transitions = 0;
		for (int y = 0; y < 8; ++y)
			for (int x = 0; x < 8; ++x)
			{
				if (x + 1 < 8) transitions += major[y * 8 + x] != major[y * 8 + x + 1];
				if (y + 1 < 8) transitions += major[y * 8 + x] != major[(y + 1) * 8 + x];
			}
		return transitions <= 20;
	}

	double EffectiveBitsOf(const std::vector<unsigned long long>& histogram)
	{
		if (histogram.size() < 64) return 0.0;
		const size_t windows = histogram.size() / 16;
		std::vector<double> population(windows, 0.0);
		for (size_t w = 0; w < windows; ++w)
			for (size_t i = w * 16; i < w * 16 + 16; ++i) population[w] += static_cast<double>(histogram[i]);
		std::vector<double> shares;
		for (size_t w = 1; w + 1 < windows; ++w)
		{
			const double pop = population[w];
			if (pop < 16.0 * 16.0) continue;
			// Judged only where the histogram's envelope is smooth on this scale (both
			// neighbouring windows within 3x): a narrow peak (a flat area with grain, true
			// 10-bit) fills only a few codes of its window without any coarse step.
			bool smooth = true;
			for (size_t k : { w - 1, w + 1 })
				smooth = smooth && population[k] >= pop / 3.0 && population[k] <= pop * 3.0;
			if (!smooth) continue;
			// The window's occupancy as a Hill number of order 4, (sum p^4)^(-1/3) / 16:
			// equally used codes count fully, codes holding few pixels (an upscale's ramp
			// values, a few dithered pixels) little. CPU model: 8-bit upscaled 2x into 10
			// bits reads ~8.8 (one-pixel occupancy: 10), true 10-bit ~10, 8-bit via PQ ~8.8.
			double fourth = 0.0;
			for (size_t i = w * 16; i < w * 16 + 16; ++i)
			{
				const double p = static_cast<double>(histogram[i]) / pop;
				fourth += (p * p) * (p * p);
			}
			if (fourth > 0.0) shares.push_back(std::pow(fourth, -1.0 / 3.0) / 16.0);
		}
		if (shares.empty()) return 0.0;
		const double share = (std::max)(1.0 / 16.0, (std::min)(1.0, RobustStats::Median(std::move(shares), RobustStats::MedianRule::Upper)));
		return std::log2(static_cast<double>(histogram.size())) + std::log2(share);
	}

	FrameCoding ReduceFrame(const std::vector<const TileMeasure*>& tiles, const std::vector<char>& eligible, bool codingFixes)
	{
		FrameCoding frame;
		if (codingFixes)
		{
			// Hunt 2 M2/M3 (source_coding_fixes): effective bits from the low-activity blocks
			// (all pixels when they are too few), by occupancy (Hill number); blocking at the grid's
			// own period; bands with two dominant levels. Exactly periodic tiles (planner Q5) are
			// no blocking evidence: their own repeat looks like a grid.
			std::vector<unsigned long long> flat, all;
			double blockSum = 0.0, blockWeight = 0.0;
			long long blocks = 0, bandEdges = 0;
			for (size_t ti = 0; ti < tiles.size(); ++ti)
			{
				const TileMeasure& s = *tiles[ti];
				if (all.size() < s.histogram.size()) all.resize(s.histogram.size(), 0ull);
				for (size_t i = 0; i < s.histogram.size(); ++i) all[i] += s.histogram[i];
				if (flat.size() < s.flatHistogram.size()) flat.resize(s.flatHistogram.size(), 0ull);
				for (size_t i = 0; i < s.flatHistogram.size(); ++i) flat[i] += s.flatHistogram[i];
				if (s.gradient > 0.05 && ti < eligible.size() && eligible[ti]) { blockSum += s.blockinessRobust; blockWeight += 1.0; }
				blocks += s.blocks;
				bandEdges += s.bandEdgesRobust;
			}
			unsigned long long flatPixels = 0;
			for (unsigned long long v : flat) flatPixels += v;
			// Enough low-activity pixels to judge several windows: a picture this flat is where
			// banding shows; otherwise the whole histogram.
			const double flatBits = flatPixels >= 16ull * 16ull * 4ull ? EffectiveBitsOf(flat) : 0.0;
			frame.effectiveBits = flatBits > 0.0 ? flatBits : EffectiveBitsOf(all);
			frame.blockiness = blockWeight > 0.0 ? blockSum / blockWeight : 1.0;
			frame.bandShare = blocks > 0 ? static_cast<double>(bandEdges) / blocks : 0.0;
			const double blocked = (std::min)(1.0, (std::max)(0.0, (frame.blockiness - 1.1) / 0.6));
			const double banded = (std::min)(1.0, (std::max)(0.0, frame.bandShare / 0.2));
			frame.bitrateQuality = 1.0 - (std::max)(blocked, banded);
			return frame;
		}

		// Effective bit depth: the share of codes in use. Content made with
		// fewer levels leaves gaps however it was mapped since (8-bit x 4, or
		// through a curve such as SDR re-encoded to PQ). Windows of 16 codes
		// with enough pixels to fill every code (16 per code) are judged; the
		// median occupied share s gives bits = log2(levels) + log2(s).
		std::vector<unsigned long long> histogram;
		double blockSum = 0.0, blockWeight = 0.0;
		long long blocks = 0, bandEdges = 0;
		for (size_t ti = 0; ti < tiles.size(); ++ti)
		{
			const TileMeasure& s = *tiles[ti];
			if (histogram.size() < s.histogram.size()) histogram.resize(s.histogram.size(), 0ull);
			for (size_t i = 0; i < s.histogram.size(); ++i) histogram[i] += s.histogram[i];
			// Blocking from tiles with some variation (a flat tile has no steps to compare).
			if (s.gradient > 0.05) { blockSum += s.blockiness; blockWeight += 1.0; }
			blocks += s.blocks;
			bandEdges += s.bandEdges;
		}
		if (histogram.size() >= 64)
		{
			std::vector<double> shares;
			for (size_t w = 0; w + 16 <= histogram.size(); w += 16)
			{
				unsigned long long pixels = 0;
				int used = 0;
				for (size_t i = w; i < w + 16; ++i) { pixels += histogram[i]; used += histogram[i] > 0; }
				if (pixels >= 16ull * 16ull) shares.push_back(used / 16.0);
			}
			if (!shares.empty())
			{
				const double share = (std::max)(1.0 / 16.0, RobustStats::Median(std::move(shares), RobustStats::MedianRule::Upper));
				frame.effectiveBits = std::log2(static_cast<double>(histogram.size())) + std::log2(share);
			}
		}
		frame.blockiness = blockWeight > 0.0 ? blockSum / blockWeight : 1.0;
		frame.bandShare = blocks > 0 ? static_cast<double>(bandEdges) / blocks : 0.0;
		// 1 = clean; blocking from 1.1 (none visible) to 1.7 (heavy); banding
		// from no band-edge blocks to a fifth of all blocks.
		const double blocked = (std::min)(1.0, (std::max)(0.0, (frame.blockiness - 1.1) / 0.6));
		const double banded = (std::min)(1.0, (std::max)(0.0, frame.bandShare / 0.2));
		frame.bitrateQuality = 1.0 - (std::max)(blocked, banded);
		return frame;
	}

	// ---- the product's bytes ----
	namespace
	{
		constexpr uint32_t kMagic = 0x31454350u;   // "PCE1"
		struct Header { uint32_t magic, version, tiles, tileSize, codeMaximum; };
		template <class T> void Put(std::vector<uint8_t>& out, const T& v)
		{
			const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
			out.insert(out.end(), p, p + sizeof(T));
		}
		template <class T> bool Take(const uint8_t*& p, const uint8_t* end, T& v)
		{
			if (size_t(end - p) < sizeof(T)) return false;
			std::memcpy(&v, p, sizeof(T));
			p += sizeof(T);
			return true;
		}
		void PutArray(std::vector<uint8_t>& out, const std::vector<unsigned>& a)
		{
			Put(out, uint32_t(a.size()));
			const uint8_t* p = reinterpret_cast<const uint8_t*>(a.data());
			out.insert(out.end(), p, p + a.size() * sizeof(unsigned));
		}
		bool TakeArray(const uint8_t*& p, const uint8_t* end, std::vector<unsigned>& a)
		{
			uint32_t n = 0;
			if (!Take(p, end, n) || size_t(end - p) / sizeof(unsigned) < n) return false;
			a.resize(n);
			if (n != 0) std::memcpy(a.data(), p, size_t(n) * sizeof(unsigned));
			p += size_t(n) * sizeof(unsigned);
			return true;
		}
	}

	std::vector<uint8_t> Serialise(const std::vector<TileMeasure>& tiles, int tileSize, int codeMaximum)
	{
		size_t totalBytes = sizeof(Header);
		constexpr size_t kTileFixedBytes = 4 * sizeof(double) + 4 * sizeof(int32_t) + 2 * sizeof(uint32_t);
		for (const TileMeasure& t : tiles)
			totalBytes += kTileFixedBytes + (t.histogram.size() + t.flatHistogram.size()) * sizeof(unsigned);
		std::vector<uint8_t> out;
		out.reserve(totalBytes);
		const Header h{ kMagic, kUnitVersion, uint32_t(tiles.size()), uint32_t(tileSize), uint32_t(codeMaximum) };
		Put(out, h);
		for (const TileMeasure& t : tiles)
		{
			Put(out, t.blockiness); Put(out, t.gradient); Put(out, t.blockinessRobust); Put(out, t.blockPeriod);
			Put(out, int32_t(t.blocks)); Put(out, int32_t(t.bandEdges)); Put(out, int32_t(t.flatBlocks)); Put(out, int32_t(t.bandEdgesRobust));
			PutArray(out, t.histogram);
			PutArray(out, t.flatHistogram);
		}
		return out;
	}

	bool Deserialise(const uint8_t* bytes, size_t size, std::vector<TileMeasure>& tiles)
	{
		tiles.clear();
		if (bytes == nullptr) return false;
		const uint8_t* p = bytes;
		const uint8_t* end = bytes + size;
		Header h{};
		if (!Take(p, end, h) || h.magic != kMagic || h.version != kUnitVersion) return false;
		if (h.tiles > size) return false;   // a record is larger than a byte: a corrupt count cannot allocate
		tiles.resize(h.tiles);
		for (TileMeasure& t : tiles)
		{
			int32_t a = 0, b = 0, c = 0, d = 0;
			if (!Take(p, end, t.blockiness) || !Take(p, end, t.gradient) || !Take(p, end, t.blockinessRobust) || !Take(p, end, t.blockPeriod)
				|| !Take(p, end, a) || !Take(p, end, b) || !Take(p, end, c) || !Take(p, end, d)
				|| !TakeArray(p, end, t.histogram) || !TakeArray(p, end, t.flatHistogram))
			{
				tiles.clear();
				return false;
			}
			t.blocks = a; t.bandEdges = b; t.flatBlocks = c; t.bandEdgesRobust = d;
		}
		return true;
	}

	// ---- the hub and the owner fill ----
	bool MeasurePack(const TilePack& pack, std::vector<TileMeasure>& tiles)
	{
		tiles.clear();
		if (pack.tiles == 0)
			return true;   // nothing to measure (an empty frame): an empty, valid reading
		if (pack.tiles < 0 || pack.tileSize <= 0 || pack.luma.size() < size_t(pack.tiles) * size_t(pack.tileSize) * size_t(pack.tileSize))
			return false;
		tiles.resize(static_cast<size_t>(pack.tiles));
		const size_t pixels = size_t(pack.tileSize) * size_t(pack.tileSize);
		for (int t = 0; t < pack.tiles; ++t)
			tiles[static_cast<size_t>(t)] = MeasureTile(pack.luma.data() + size_t(t) * pixels, pack.tileSize, pack.tileSize, pack.codeMaximum);
		return true;
	}

	Hub& Hub::Instance()
	{
		// Leaked on purpose: never destroyed, so ~SkeletonModule during static destruction (ExtensionHub's function-static outlives a
		// function-static first touched inside a module constructor) never reaches a destroyed hub (audit-P16 SHOULD 1).
		static Hub* const hub = new Hub();
		return *hub;
	}

	uint64_t Hub::SetMemoProvider(MemoProvider provider)
	{
		std::unique_lock<std::shared_timed_mutex> g(providerMutex_);   // waits for in-flight provider calls
		provider_ = std::move(provider);
		providerToken_ = provider_ ? ++nextToken_ : 0;
		return providerToken_;
	}

	void Hub::ClearMemoProvider(uint64_t token)
	{
		std::unique_lock<std::shared_timed_mutex> g(providerMutex_);   // waits for in-flight provider calls
		if (token == 0 || token != providerToken_)
			return;   // another (newer) installation: kept
		provider_ = nullptr;
		providerToken_ = 0;
	}

	bool Hub::MeasureWithoutMemo(const TilePack& pack, std::vector<TileMeasure>& tiles)
	{
		if (!MeasurePack(pack, tiles))
			return false;
		withoutMemo_.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	void Hub::Stage(const VpSkeleton::SkeletonMemo* memoKey, uint64_t seq, std::shared_ptr<const TilePack> pack)
	{
		std::lock_guard<std::mutex> g(mutex_);
		const StagedKey key{ memoKey, seq };
		const bool existed = staged_.find(key) != staged_.end();
		staged_[key] = std::move(pack);
		if (!existed)
			stagedOrder_.push_back(key);
		size_t perMemo = 0u;
		for (const auto& kv : staged_)
			if (kv.first.first == memoKey)
				++perMemo;
		while (perMemo > 8u)
		{
			auto it = staged_.lower_bound(StagedKey{ memoKey, 0u });
			if (it == staged_.end() || it->first.first != memoKey)
				break;
			const StagedKey evicted = it->first;
			staged_.erase(it);
			stagedOrder_.erase(std::remove(stagedOrder_.begin(), stagedOrder_.end(), evicted), stagedOrder_.end());
			--perMemo;
		}
		while (staged_.size() > 64u && !stagedOrder_.empty())
		{
			const StagedKey oldest = stagedOrder_.front();
			stagedOrder_.pop_front();
			staged_.erase(oldest);
		}
	}

	std::shared_ptr<const TilePack> Hub::Staged(const VpSkeleton::SkeletonMemo* memoKey, uint64_t seq) const
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = staged_.find(StagedKey{ memoKey, seq });
		return it == staged_.end() ? nullptr : it->second;
	}

	void Hub::Unstage(const VpSkeleton::SkeletonMemo* memoKey, uint64_t seq)
	{
		std::lock_guard<std::mutex> g(mutex_);
		const StagedKey key{ memoKey, seq };
		staged_.erase(key);
		stagedOrder_.erase(std::remove(stagedOrder_.begin(), stagedOrder_.end(), key), stagedOrder_.end());
	}

	bool Hub::AcquireTiles(const void* host, uint64_t seq, std::shared_ptr<const TilePack> pack, std::vector<TileMeasure>& tiles, std::string& why)
	{
		tiles.clear();
		std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
		{
			// Called under the shared lock: the module that installed the provider cannot finish its ClearMemoProvider (in its
			// destructor) while this call runs, so the lambda's `this` is alive for the whole call (audit-P16 SHOULD 1).
			std::shared_lock<std::shared_timed_mutex> g(providerMutex_);
			if (provider_) memo = provider_(host);
		}
		if (!memo)
		{
			why = "no skeleton memo";
			return false;
		}
		Stage(memo.get(), seq, std::move(pack));
		const VpSkeleton::AcquireResult r = memo->Acquire(VpSkeleton::kCodingEvidence, seq, VpSkeleton::AcquireForm::Cpu);
		Unstage(memo.get(), seq);
		if (!r.Ok() || r.cpu == nullptr)
		{
			why = VpSkeleton::Token(r.cause);
			return false;
		}
		if (!Deserialise(r.cpu, r.cpuBytes, tiles))
		{
			why = "coding evidence bytes unreadable";
			return false;
		}
		return true;
	}

	VpSkeleton::OwnerFill MakeOwnerFill(Hub& hub, uint8_t keepFrames)
	{
		VpSkeleton::OwnerFill f;
		f.keepFrames = keepFrames;
		Hub* h = &hub;
		f.fill = [h](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) {
			std::shared_ptr<const TilePack> pack = h->Staged(&memo, req.seq);
			if (!pack) pack = h->Staged(nullptr, req.seq);
			std::vector<TileMeasure> tiles;
			if (!pack || pack->tiles <= 0 || !MeasurePack(*pack, tiles))
				return false;   // nothing staged for this frame: declined (visible)
			out.bytes = Serialise(tiles, pack->tileSize, pack->codeMaximum);
			VPV_COMPUTE_ONCE_AT("U13", req.seq, ::ComputeOnce::Variant(0));   // compute-once detector 2 (15d J2): P16 default variant, counted only when computed
			return true;
		};
		return f;
	}

	namespace
	{
		const void* GpuOutputTag()
		{
			static const int tag = 16;   // distinct value prevents /OPT:ICF COMDAT merging
			return &tag;
		}

		inline int NativeCodeFromQ6(float cQ6, float scaleFromQ6, int codeMax)
		{
			const int v = static_cast<int>(std::floor(cQ6 * scaleFromQ6 + 0.5f));
			return (std::min)(codeMax, (std::max)(0, v));
		}

		inline uint64_t BoundaryStepsInRange1D(int lo, int hi, int period)
		{
			if (hi - lo <= 1 || lo < 0 || period <= 0)
				return 0u;
			return static_cast<uint64_t>((hi - 1) / period - lo / period);
		}
	}

	bool GpuFrameSummary::ExactCopyOf(uint32_t a, uint32_t b)
	{
		return a != 0u && a == b;
	}

	BitDepthLaw BitDepthConfig(int sourceBits)
	{
		BitDepthLaw law;
		const int bits = (sourceBits >= 8 && sourceBits <= 12) ? sourceBits : 10;
		law.sourceBits = bits;
		law.codeMax = (1 << bits) - 1;
		law.axisScale = bits >= static_cast<int>(Vpv::AnalysisDomain::kAxisBits)
			? (1 << (bits - static_cast<int>(Vpv::AnalysisDomain::kAxisBits)))
			: 1;
		law.minBandStep = bits >= static_cast<int>(Vpv::AnalysisDomain::kAxisBits) ? 2 * law.axisScale : 1;
		law.maxBandStep = 8 * law.axisScale;
		law.scaleFromQ6 = std::ldexp(1.0f, bits - static_cast<int>(Vpv::AnalysisDomain::kAxisBits));
		return law;
	}

	GpuFrameSummary ReduceGpuBlocks(const float* blockRgba32f, const float* periodRgba32f,
		int gridW, int gridH, int width, int height, int blockSize,
		int rectLeft, int rectTop, int rectRight, int rectBottom, int sourceBits)
	{
		GpuFrameSummary out;
		if (!blockRgba32f || !periodRgba32f || gridW <= 0 || gridH <= 0 || width <= 0 || height <= 0 || blockSize <= 0)
			return out;
		const BitDepthLaw law = BitDepthConfig(sourceBits);
		const int loX = (std::max)(0, (std::min)(width, rectLeft));
		const int loY = (std::max)(0, (std::min)(height, rectTop));
		const int hiX = rectRight > loX ? (std::min)(width, rectRight) : width;
		const int hiY = rectBottom > loY ? (std::min)(height, rectBottom) : height;
		const int picW = hiX - loX;
		const int picH = hiY - loY;
		if (picW <= 0 || picH <= 0)
			return out;

		double sumAll = 0.0, sumB8 = 0.0, sumB12 = 0.0, sumB16 = 0.0, sumB24 = 0.0, sumB48 = 0.0;
		uint32_t frameHash = 2166136261u;
		for (int by = 0; by < gridH; ++by)
		{
			const int f0y = by * blockSize;
			const int f1y = (std::min)(f0y + blockSize, height);
			const int a0y = (std::max)(f0y, loY);
			const int a1y = (std::min)(f1y, hiY);
			for (int bx = 0; bx < gridW; ++bx)
			{
				const int f0x = bx * blockSize;
				const int f1x = (std::min)(f0x + blockSize, width);
				const int a0x = (std::max)(f0x, loX);
				const int a1x = (std::min)(f1x, hiX);
				if (a1x <= a0x || a1y <= a0y)
					continue;
				const size_t idx = (static_cast<size_t>(by) * static_cast<size_t>(gridW) + static_cast<size_t>(bx)) * 4u;
				const float b0 = blockRgba32f[idx + 0], b1 = blockRgba32f[idx + 1];
				const float b2 = blockRgba32f[idx + 2], b3 = blockRgba32f[idx + 3];
				const float p0 = periodRgba32f[idx + 0], p1 = periodRgba32f[idx + 1];
				const float p2 = periodRgba32f[idx + 2], p3 = periodRgba32f[idx + 3];
				const auto validSum = [](float v) { return std::isfinite(v) && v >= 0.0f && v <= 1.0e9f; };
				if (!validSum(b0) || !validSum(b1)
					|| !(std::isfinite(b2) && b2 >= 0.0f && b2 <= 65535.0f)
					|| !(std::isfinite(b3) && b3 >= 0.0f && b3 <= 3.3554432e7f)
					|| !validSum(p0) || !validSum(p1) || !validSum(p2) || !validSum(p3))
				{
					out = GpuFrameSummary{};
					out.frameHash32 = 0u;
					return out;
				}
				sumAll += static_cast<double>(b0);
				sumB16 += static_cast<double>(b1);
				const int packed = static_cast<int>(std::lround(b2));
				out.bandEdges += packed / 256;
				out.flatBlocks += packed % 256;
				out.totalSubBlocks += ((a1x - a0x) / 8) * ((a1y - a0y) / 8);
				const uint32_t blkHash = static_cast<uint32_t>(std::lround(b3)) & 0x00FFFFFFu;
				frameHash = (frameHash ^ blkHash) * 16777619u;

				sumB8 += static_cast<double>(p0);
				sumB12 += static_cast<double>(p1);
				sumB24 += static_cast<double>(p2);
				sumB48 += static_cast<double>(p3);
			}
		}
		out.frameHash32 = frameHash == 0u ? 1u : frameHash;

		const uint64_t cntAll = static_cast<uint64_t>(picW > 1 ? picW - 1 : 0) * static_cast<uint64_t>(picH)
			+ static_cast<uint64_t>(picH > 1 ? picH - 1 : 0) * static_cast<uint64_t>(picW);
		const uint64_t cntB8 = BoundaryStepsInRange1D(loX, hiX, 8) * static_cast<uint64_t>(picH) + BoundaryStepsInRange1D(loY, hiY, 8) * static_cast<uint64_t>(picW);
		const uint64_t cntB12 = BoundaryStepsInRange1D(loX, hiX, 12) * static_cast<uint64_t>(picH) + BoundaryStepsInRange1D(loY, hiY, 12) * static_cast<uint64_t>(picW);
		const uint64_t cntB16 = BoundaryStepsInRange1D(loX, hiX, 16) * static_cast<uint64_t>(picH) + BoundaryStepsInRange1D(loY, hiY, 16) * static_cast<uint64_t>(picW);
		const uint64_t cntB24 = BoundaryStepsInRange1D(loX, hiX, 24) * static_cast<uint64_t>(picH) + BoundaryStepsInRange1D(loY, hiY, 24) * static_cast<uint64_t>(picW);
		const uint64_t cntB48 = BoundaryStepsInRange1D(loX, hiX, 48) * static_cast<uint64_t>(picH) + BoundaryStepsInRange1D(loY, hiY, 48) * static_cast<uint64_t>(picW);
		const double floorCodes = 0.25 * static_cast<double>(law.axisScale);

		auto contrast = [floorCodes](double bSum, uint64_t bCnt, double inSum, uint64_t inCnt) -> double {
			if (bCnt == 0u || inCnt == 0u)
				return 1.0;
			const double edge = bSum / static_cast<double>(bCnt);
			const double inner = (std::max)(0.0, inSum) / static_cast<double>(inCnt);
			return (edge + floorCodes) / (inner + floorCodes);
		};
		out.blockiness8 = contrast(sumB8, cntB8, sumAll - sumB8, cntAll > cntB8 ? cntAll - cntB8 : 0u);
		out.blockiness12 = contrast(sumB12, cntB12, sumAll - sumB12, cntAll > cntB12 ? cntAll - cntB12 : 0u);
		// MeasureTile::blockiness excludes both 8px and 16px boundary positions (which are exactly sumB8) from inner16.
		out.blockiness16 = contrast(sumB16, cntB16, sumAll - sumB8, cntAll > cntB8 ? cntAll - cntB8 : 0u);
		out.blockiness24 = contrast(sumB24, cntB24, sumAll - sumB24, cntAll > cntB24 ? cntAll - cntB24 : 0u);
		out.blockiness48 = contrast(sumB48, cntB48, sumAll - sumB48, cntAll > cntB48 ? cntAll - cntB48 : 0u);
		out.blockiness = (std::max)(out.blockiness8, out.blockiness16);

		// Symmetric complement contrast for period discrimination across {8, 12, 16, 24, 48}: every period P is
		// scored against all non-P positions (sumAll - sumB_P) so harmonic sub-grids (e.g. 16 inside 8) cannot
		// outscore the fundamental period by excluding odd-8 boundaries from their denominator.
		const double periodScore16 = contrast(sumB16, cntB16, sumAll - sumB16, cntAll > cntB16 ? cntAll - cntB16 : 0u);
		const double periods[5] = { 8.0, 12.0, 16.0, 24.0, 48.0 };
		const double vals[5] = { out.blockiness8, out.blockiness12, periodScore16, out.blockiness24, out.blockiness48 };
		double bestVal = 1.0 + 1e-6;
		double bestPeriod = 0.0;
		for (int i = 0; i < 5; ++i)
			if (vals[i] > bestVal)
			{
				bestVal = vals[i];
				bestPeriod = periods[i];
			}
		out.dominantPeriod = bestPeriod;
		return out;
	}

	void ComputeGpuBlockReference(const uint16_t* lumaMsbAligned, int stride, int width, int height, int blockSize,
		int rectLeft, int rectTop, int rectRight, int rectBottom, int sourceBits,
		std::vector<float>& outBlockRgba32f, std::vector<float>& outPeriodRgba32f)
	{
		outBlockRgba32f.clear();
		outPeriodRgba32f.clear();
		if (!lumaMsbAligned || stride < width || width <= 0 || height <= 0 || blockSize <= 0)
			return;
		const BitDepthLaw law = BitDepthConfig(sourceBits);
		const int loX = (std::max)(0, (std::min)(width, rectLeft));
		const int loY = (std::max)(0, (std::min)(height, rectTop));
		const int hiX = rectRight > loX ? (std::min)(width, rectRight) : width;
		const int hiY = rectBottom > loY ? (std::min)(height, rectBottom) : height;
		const int gw = (width + blockSize - 1) / blockSize;
		const int gh = (height + blockSize - 1) / blockSize;
		outBlockRgba32f.assign(static_cast<size_t>(gw) * static_cast<size_t>(gh) * 4u, 0.0f);
		outPeriodRgba32f.assign(static_cast<size_t>(gw) * static_cast<size_t>(gh) * 4u, 0.0f);

		auto sampleQ6 = [&](int x, int y) -> float {
			const int cx = (std::min)(hiX - 1, (std::max)(loX, x));
			const int cy = (std::min)(hiY - 1, (std::max)(loY, y));
			return static_cast<float>(lumaMsbAligned[static_cast<size_t>(cy) * static_cast<size_t>(stride) + static_cast<size_t>(cx)]) / 64.0f;
		};

		for (int by = 0; by < gh; ++by)
		{
			const int f0y = by * blockSize;
			const int f1y = (std::min)(f0y + blockSize, height);
			const int a0y = (std::max)(f0y, loY);
			const int a1y = (std::min)(f1y, hiY);
			for (int bx = 0; bx < gw; ++bx)
			{
				const int f0x = bx * blockSize;
				const int f1x = (std::min)(f0x + blockSize, width);
				const int a0x = (std::max)(f0x, loX);
				const int a1x = (std::min)(f1x, hiX);
				if (a1x <= a0x || a1y <= a0y)
					continue;
				uint32_t sumAll = 0u; // CE-3: exact integer law, same as the GLSL p16_sum_all (float loses integers past 2^24)
				float sumB8 = 0.0f, sumB12 = 0.0f, sumB16 = 0.0f, sumB24 = 0.0f, sumB48 = 0.0f;
				uint32_t hash = 2166136261u;
				for (int y = a0y; y < a1y; ++y)
				{
					const uint32_t upy = static_cast<uint32_t>(y);
					for (int x = a0x; x < a1x; ++x)
					{
						const uint32_t upx = static_cast<uint32_t>(x);
						const int cc = NativeCodeFromQ6(sampleQ6(x, y), law.scaleFromQ6, law.codeMax);
						hash = (hash ^ static_cast<uint32_t>(cc)) * 16777619u;
						if (x + 1 < hiX)
						{
							const int cr = NativeCodeFromQ6(sampleQ6(x + 1, y), law.scaleFromQ6, law.codeMax);
							const float dh = std::fabs(static_cast<float>(cr - cc));
							sumAll += static_cast<uint32_t>(dh);
							if ((upx & 7u) == 7u) sumB8 += dh;
							if ((upx % 12u) == 11u) sumB12 += dh;
							if ((upx & 15u) == 15u) sumB16 += dh;
							if ((upx % 24u) == 23u) sumB24 += dh;
							if ((upx % 48u) == 47u) sumB48 += dh;
						}
						if (y + 1 < hiY)
						{
							const int cd = NativeCodeFromQ6(sampleQ6(x, y + 1), law.scaleFromQ6, law.codeMax);
							const float dv = std::fabs(static_cast<float>(cd - cc));
							sumAll += static_cast<uint32_t>(dv);
							if ((upy & 7u) == 7u) sumB8 += dv;
							if ((upy % 12u) == 11u) sumB12 += dv;
							if ((upy & 15u) == 15u) sumB16 += dv;
							if ((upy % 24u) == 23u) sumB24 += dv;
							if ((upy % 48u) == 47u) sumB48 += dv;
						}
					}
				}
				int bandEdges = 0, flatBlocks = 0;
				for (int sby = a0y; sby + 8 <= a1y; sby += 8)
				{
					for (int sbx = a0x; sbx + 8 <= a1x; sbx += 8)
					{
						int bLo = law.codeMax, bHi = 0;
						for (int yy = 0; yy < 8; ++yy)
							for (int xx = 0; xx < 8; ++xx)
							{
								const int bv = NativeCodeFromQ6(sampleQ6(sbx + xx, sby + yy), law.scaleFromQ6, law.codeMax);
								bLo = (std::min)(bLo, bv);
								bHi = (std::max)(bHi, bv);
							}
						if (bHi == bLo)
							++flatBlocks;
						else if (bHi - bLo <= law.maxBandStep)
						{
							bool twoLevels = true;
							for (int yy = 0; yy < 8 && twoLevels; ++yy)
								for (int xx = 0; xx < 8; ++xx)
								{
									const int bv = NativeCodeFromQ6(sampleQ6(sbx + xx, sby + yy), law.scaleFromQ6, law.codeMax);
									if (bv != bLo && bv != bHi) { twoLevels = false; break; }
								}
							if (twoLevels)
							{
								++flatBlocks;
								if (bHi - bLo >= law.minBandStep)
									++bandEdges;
							}
						}
					}
				}
				const size_t idx = (static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)) * 4u;
				outBlockRgba32f[idx + 0] = static_cast<float>(sumAll);
				outBlockRgba32f[idx + 1] = sumB16;
				outBlockRgba32f[idx + 2] = static_cast<float>(bandEdges * 256 + flatBlocks);
				outBlockRgba32f[idx + 3] = static_cast<float>(hash & 0x00FFFFFFu);
				outPeriodRgba32f[idx + 0] = sumB8;
				outPeriodRgba32f[idx + 1] = sumB12;
				outPeriodRgba32f[idx + 2] = sumB24;
				outPeriodRgba32f[idx + 3] = sumB48;
			}
		}
	}

	bool UnpackGpuForensics(const float* forensicRgba32f, size_t floatCount, uint64_t maxPixels,
		GpuFrameSummary& inoutSummary)
	{
		inoutSummary.hasForensics = false;
		std::memset(inoutSummary.hist10, 0, sizeof(inoutSummary.hist10));
		std::memset(inoutSummary.smoothD1Counts, 0, sizeof(inoutSummary.smoothD1Counts));
		std::memset(inoutSummary.msbLsbTable, 0, sizeof(inoutSummary.msbLsbTable));
		if (forensicRgba32f == nullptr || floatCount < kForensicTotalWords)
			return false;
		const double cap = static_cast<double>(maxPixels > 0u ? maxPixels : 67108864ull);
		uint64_t histTotal = 0;
		for (size_t i = 0; i < kForensicHistBins; ++i)
		{
			const double v = static_cast<double>(forensicRgba32f[i]);
			if (!std::isfinite(v) || v < -0.5 || v > cap + 0.5)
				return false;
			const uint32_t c = v > 0.0 ? static_cast<uint32_t>(std::llround(v)) : 0u;
			inoutSummary.hist10[i] = c;
			histTotal += c;
		}
		for (size_t i = 0; i < kForensicD1Bins; ++i)
		{
			const double v = static_cast<double>(forensicRgba32f[kForensicHistBins + i]);
			if (!std::isfinite(v) || v < -0.5 || v > cap + 0.5)
				return false;
			inoutSummary.smoothD1Counts[i] = v > 0.0 ? static_cast<uint32_t>(std::llround(v)) : 0u;
		}
		for (size_t q = 0; q < 4u; ++q)
		{
			for (size_t r = 0; r < 4u; ++r)
			{
				const double v = static_cast<double>(forensicRgba32f[kForensicHistBins + kForensicD1Bins + q * 4u + r]);
				if (!std::isfinite(v) || v < -0.5 || v > cap + 0.5)
					return false;
				inoutSummary.msbLsbTable[q][r] = v > 0.0 ? static_cast<uint32_t>(std::llround(v)) : 0u;
			}
		}
		inoutSummary.hasForensics = (histTotal > 0u);
		return inoutSummary.hasForensics;
	}

	void ComputeGpuForensicReference(const uint16_t* lumaMsbAligned, int stride, int width, int height, int blockSize,
		int rectLeft, int rectTop, int rectRight, int rectBottom,
		const float* auxS5Rgba32f, int gridW, int gridH,
		std::vector<float>& outForensicRgba32f)
	{
		outForensicRgba32f.assign(kForensicTotalWords, 0.0f);
		if (lumaMsbAligned == nullptr || stride < width || width <= 0 || height <= 0 || blockSize <= 0)
			return;
		const int loX = (std::max)(0, (std::min)(width, rectLeft));
		const int loY = (std::max)(0, (std::min)(height, rectTop));
		const int hiX = rectRight > loX ? (std::min)(width, rectRight) : width;
		const int hiY = rectBottom > loY ? (std::min)(height, rectBottom) : height;
		if (hiX <= loX || hiY <= loY)
			return;
		auto isOverlay = [&](int px, int py) -> bool {
			if (auxS5Rgba32f == nullptr || gridW <= 0 || gridH <= 0)
				return false;
			const int bx = (std::max)(0, (std::min)(gridW - 1, px / blockSize));
			const int by = (std::max)(0, (std::min)(gridH - 1, py / blockSize));
			return auxS5Rgba32f[(static_cast<size_t>(by) * static_cast<size_t>(gridW) + static_cast<size_t>(bx)) * 4u] > 0.5f;
		};
		auto code10At = [&](int px, int py) -> int {
			const int cx = (std::max)(loX, (std::min)(hiX - 1, px));
			const int cy = (std::max)(loY, (std::min)(hiY - 1, py));
			const uint16_t raw = lumaMsbAligned[static_cast<size_t>(cy) * static_cast<size_t>(stride) + static_cast<size_t>(cx)];
			const float q6 = std::floor(static_cast<float>(raw) + 0.5f) / 64.0f;
			const int c = static_cast<int>(std::floor(q6 + 0.5f));
			return (std::max)(0, (std::min)(1023, c));
		};
		uint32_t hist[kForensicHistBins] = {};
		uint32_t d1[kForensicD1Bins] = {};
		uint32_t msb[4][4] = {};
		for (int y = loY; y < hiY; ++y)
		{
			for (int x = loX; x < hiX; ++x)
			{
				if (isOverlay(x, y))
					continue;
				const int cc = code10At(x, y);
				++hist[static_cast<size_t>(cc)];
				if (cc != 0 && cc != 16 && cc != 64 && cc != 940 && cc != 1023)
					++msb[(cc >> 8) & 3][cc & 3];
				if (x > loX && x + 1 < hiX && y > loY && y + 1 < hiY && !isOverlay(x + 1, y))
				{
					const int cl = code10At(x - 1, y);
					const int cr = code10At(x + 1, y);
					const int cu = code10At(x, y - 1);
					const int cd = code10At(x, y + 1);
					const int cru = code10At(x + 1, y - 1);
					const int crd = code10At(x + 1, y + 1);
					const int adx = std::abs(cr - cc);
					const int d2x = std::abs(cr - 2 * cc + cl);
					const int d2y = std::abs(cd - 2 * cc + cu);
					const int ady0 = std::abs(cd - cu);
					const int ady1 = std::abs(crd - cru);
					if (adx >= 1 && adx <= 8 && (std::max)(d2x, d2y) <= adx && ady0 <= 4 && ady1 <= 4)
						++d1[static_cast<size_t>(adx - 1)];
				}
			}
		}
		for (size_t i = 0; i < kForensicHistBins; ++i)
			outForensicRgba32f[i] = static_cast<float>(hist[i]);
		for (size_t i = 0; i < kForensicD1Bins; ++i)
			outForensicRgba32f[kForensicHistBins + i] = static_cast<float>(d1[i]);
		for (size_t q = 0; q < 4u; ++q)
			for (size_t r = 0; r < 4u; ++r)
				outForensicRgba32f[kForensicHistBins + kForensicD1Bins + q * 4u + r] = static_cast<float>(msb[q][r]);
	}

	GpuRegistry& GpuRegistry::Instance()
	{
		static GpuRegistry* const instance = new GpuRegistry();
		return *instance;
	}

	void GpuRegistry::Publish(const void* host, const GpuBlockOutput& output)
	{
		if (output.blockTex == nullptr || output.periodTex == nullptr)
			return;
		// Derived per-host cap matching RegionStatsKernel's P16 ring: history 2 + current 1 + kAheadCeiling (zero magic literal).
		constexpr size_t kMaxPerHost = static_cast<size_t>(VpSkeleton::RingWindowFrames(2u, VpSkeleton::kAheadCeiling));
		std::lock_guard<std::mutex> g(mutex_);
		std::vector<GpuBlockOutput>& vec = hosts_[host];
		for (GpuBlockOutput& e : vec)
			if (e.seq == output.seq)
			{
				e = output;
				return;
			}
		if (vec.size() >= kMaxPerHost)
			vec.erase(vec.begin());
		vec.push_back(output);
	}

	bool GpuRegistry::Find(const void* host, uint64_t seq, uint64_t epoch, GpuBlockOutput* out) const
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = hosts_.find(host);
		if (it == hosts_.end())
			return false;
		for (auto r = it->second.rbegin(); r != it->second.rend(); ++r)
			if (r->seq == seq && r->epoch == epoch)
			{
				if (out)
					*out = *r;
				return true;
			}
		return false;
	}

	void GpuRegistry::Erase(const void* host, uint64_t seq)
	{
		std::vector<GpuBlockOutput> dropped;
		{
			std::lock_guard<std::mutex> g(mutex_);
			const auto it = hosts_.find(host);
			if (it != hosts_.end())
			{
				std::vector<GpuBlockOutput>& vec = it->second;
				for (auto e = vec.begin(); e != vec.end();)
				{
					if (e->seq == seq)
					{
						dropped.push_back(std::move(*e));
						e = vec.erase(e);
					}
					else
						++e;
				}
				if (vec.empty())
					hosts_.erase(it);
			}
		}
	}

	void GpuRegistry::ClearHost(const void* host)
	{
		std::vector<GpuBlockOutput> dropped;
		{
			std::lock_guard<std::mutex> g(mutex_);
			const auto it = hosts_.find(host);
			if (it != hosts_.end())
			{
				dropped.swap(it->second);
				hosts_.erase(it);
			}
		}
		// FP3: the CPU summaries reduced from these grids go with them (every ClearHost site of the P16 outputs is a discontinuity,
		// teardown or graph rebuild after which a summary of the old epoch must never be read).
		SummaryRegistry::Instance().ClearHost(host);
	}

	size_t SummaryRegistry::CapacityPerHost()
	{
		return static_cast<size_t>(VpSkeleton::RingWindowFrames(2u, VpSkeleton::kAheadCeiling));
	}

	SummaryRegistry& SummaryRegistry::Instance()
	{
		static SummaryRegistry* const instance = new SummaryRegistry();
		return *instance;
	}

	void SummaryRegistry::Publish(const void* host, const SummaryEntry& entry)
	{
		std::lock_guard<std::mutex> g(mutex_);
		PublishLocked(host, entry);
	}

	void SummaryRegistry::PublishLocked(const void* host, const SummaryEntry& entry)
	{
		std::vector<SummaryEntry>& vec = hosts_[host].entries;
		bool replaced = false;
		for (SummaryEntry& e : vec)
			if (e.seq == entry.seq)
			{
				e = entry;
				replaced = true;
				break;
			}
		if (!replaced)
		{
			if (vec.size() >= CapacityPerHost())
			{
				// Bounded: the oldest seq goes first (by seq, not by arrival: an ahead frame may publish before an older one).
				size_t oldest = 0;
				for (size_t i = 1; i < vec.size(); ++i)
					if (vec[i].seq < vec[oldest].seq)
						oldest = i;
				vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(oldest));
			}
			vec.push_back(entry);
		}
		if (entry.missing)
			missing_.fetch_add(1, std::memory_order_relaxed);
		else
			published_.fetch_add(1, std::memory_order_relaxed);
	}

	void SummaryRegistry::MarkMissing(const void* host, uint64_t seq, uint64_t epoch, int sourceBits)
	{
		SummaryEntry e;
		e.seq = seq;
		e.epoch = epoch;
		e.sourceBits = sourceBits;
		e.missing = true;
		Publish(host, e);
	}

	bool SummaryRegistry::Find(const void* host, uint64_t seq, uint64_t epoch, SummaryEntry* out) const
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = hosts_.find(host);
		if (it == hosts_.end())
			return false;
		for (const SummaryEntry& e : it->second.entries)
			if (e.seq == seq && e.epoch == epoch)
			{
				if (out)
					*out = e;
				return true;
			}
		return false;
	}

	bool SummaryRegistry::FindSeq(const void* host, uint64_t seq, SummaryEntry* out) const
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = hosts_.find(host);
		if (it == hosts_.end())
			return false;
		for (const SummaryEntry& e : it->second.entries)
			if (e.seq == seq)
			{
				if (out)
					*out = e;
				return true;
			}
		return false;
	}

	bool SummaryRegistry::NewestSeq(const void* host, uint64_t* seq) const
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = hosts_.find(host);
		if (it == hosts_.end() || it->second.entries.empty())
			return false;
		uint64_t best = it->second.entries.front().seq;
		for (const SummaryEntry& e : it->second.entries)
			best = (std::max)(best, e.seq);
		if (seq)
			*seq = best;
		return true;
	}

	void SummaryRegistry::SetActive(const void* host, bool active)
	{
		std::lock_guard<std::mutex> g(mutex_);
		if (!active)
		{
			const auto it = hosts_.find(host);
			if (it != hosts_.end())
				it->second.active = false;
			return;
		}
		hosts_[host].active = true;
	}

	bool SummaryRegistry::Active(const void* host) const
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = hosts_.find(host);
		return it != hosts_.end() && it->second.active;
	}

	void SummaryRegistry::SetForensicWanted(const void* host, bool wanted)
	{
		if (host == nullptr)
			return;
		std::lock_guard<std::mutex> g(mutex_);
		if (!wanted)
		{
			const auto it = hosts_.find(host);
			if (it != hosts_.end())
				it->second.forensicWanted = false;
			return;
		}
		hosts_[host].forensicWanted = true;
	}

	bool SummaryRegistry::ForensicWanted(const void* host) const
	{
		if (host == nullptr)
			return false;
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = hosts_.find(host);
		return it != hosts_.end() && it->second.forensicWanted;
	}

	size_t SummaryRegistry::CountOf(const void* host) const
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = hosts_.find(host);
		return it == hosts_.end() ? 0u : it->second.entries.size();
	}

	uint64_t SummaryRegistry::Generation(const void* host) const
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = generations_.find(host);
		return it == generations_.end() ? 0u : it->second;
	}

	bool SummaryRegistry::PublishIfCurrent(const void* host, uint64_t generation, const SummaryEntry& entry)
	{
		// ONE critical section: a ClearHost cannot slip in between the generation check and the store.
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = generations_.find(host);
		if ((it == generations_.end() ? 0u : it->second) != generation)
			return false;
		PublishLocked(host, entry);
		return true;
	}

	void SummaryRegistry::ClearHost(const void* host)
	{
		std::lock_guard<std::mutex> g(mutex_);
		const auto it = hosts_.find(host);
		const bool keepForensicWanted = (it != hosts_.end() && it->second.forensicWanted);
		hosts_.erase(host);
		if (keepForensicWanted)
			hosts_[host].forensicWanted = true;
		++generations_[host];
	}

	const GpuBlockOutput* GpuOutputOf(const VpSkeleton::AcquireResult& r)
	{
		return r.Ok() && r.gpu.textureSet == GpuOutputTag()
			? static_cast<const GpuBlockOutput*>(r.gpu.keepAlive.get())
			: nullptr;
	}

	VpSkeleton::OwnerFill MakeGpuOwnerFill()
	{
		VpSkeleton::OwnerFill f;
		f.view = true;            // textures are owned & VRAM-accounted by RegionStatsKernel::PrivateBytes (zero double-count)
		f.frameScoped = false;
		f.historyFrames = 2;      // Products.h:1321 history 2 (N-1 / N-2 copy-flag window)
		f.renderThreadOnly = true;
		f.jobClass = VpSkeleton::JobClass::Core;
		f.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& memo, VpSkeleton::OwnerFillOutput& out) -> bool {
			const uint64_t epoch = memo.Epoch();
			GpuBlockOutput found;
			std::shared_ptr<const void> p11Pin;
			if (!GpuRegistry::Instance().Find(req.host, req.seq, epoch, &found))
			{
				// P-09 single-pass cross-publish: trigger P11's fused pass ONCE so GPU pass count == 1 in either Acquire order.
				const VpSkeleton::AcquireResult p11 = memo.Acquire(VpSkeleton::kP11RegionBlockStats, req.seq, VpSkeleton::AcquireForm::Gpu);
				if (!p11.Ok())
				{
					out.declineReason = std::string("p16: fused P11 pass unavailable (") + VpSkeleton::Token(p11.cause) + ")";
					return false;
				}
				p11Pin = p11.pin;
				if (!GpuRegistry::Instance().Find(req.host, req.seq, epoch, &found))
				{
					out.declineReason = "p16: fused P11 pass did not publish coding evidence for this seq";
					return false;
				}
			}
			struct Hold
			{
				GpuBlockOutput output;
				std::shared_ptr<const void> p11Pin;
			};
			std::shared_ptr<Hold> hold = std::make_shared<Hold>();
			hold->output = found;
			hold->p11Pin = std::move(p11Pin);
			out.scope = VpSkeleton::OwnerFillOutput::Scope::Window;
			out.gpu.resource = found.blockTex;
			out.gpu.view = found.periodTex;
			out.gpu.textureSet = GpuOutputTag();
			out.gpu.seq = req.seq;
			out.gpu.width = found.gridW;
			out.gpu.height = found.gridH;
			out.gpu.bytes = 0;   // accounted in RegionStatsKernel::PrivateBytes
			out.gpu.keepAlive = std::shared_ptr<void>(hold, static_cast<void*>(&hold->output));
			return true;
		};
		return f;
	}
}
}
