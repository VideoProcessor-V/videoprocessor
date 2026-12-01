// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Test helper (header-only): synthetic luma frames in 10-bit studio codes for the region evidence tests (CPU and WARP).
// Deterministic: a fixed xorshift generator and Box-Muller, no std distributions.
#pragma once

#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <vector>

namespace VideoProcessorTest
{
	namespace RegionSynth
	{
		using GrainSplit::Plane;

		struct Rng
		{
			uint64_t s;
			explicit Rng(uint64_t seed) : s(seed * 2654435761ull + 0x9E3779B97F4A7C15ull) {}
			double Uniform()
			{
				s ^= s << 13; s ^= s >> 7; s ^= s << 17;
				return (static_cast<double>(s >> 11) + 0.5) / 9007199254740992.0;
			}
			double Gauss()
			{
				const double u = Uniform(), v = Uniform();
				return std::sqrt(-2.0 * std::log(u)) * std::cos(6.283185307179586 * v);
			}
		};

		inline Plane Flat(int w, int h, double code) { return Plane(w, h, code); }

		inline void AddGrain(Plane& p, double sigma, uint64_t seed)
		{
			Rng r(seed);
			for (double& v : p.v) v += sigma * r.Gauss();
		}

		// Fills rows/columns outside `picture` with a bar code (black 64 by default).
		inline void Bars(Plane& p, const RegionEvidence::Rect& picture, double code = 64.0)
		{
			for (int y = 0; y < p.h; ++y)
				for (int x = 0; x < p.w; ++x)
					if (x < picture.left || x >= picture.right || y < picture.top || y >= picture.bottom) p.at(x, y) = code;
		}

		// A vertical step at column `edgeX` (lo left, hi right) and optional ringing (damped oscillation) on both sides.
		inline Plane Step(int w, int h, int edgeX, double lo, double hi, double ringAmp)
		{
			Plane p(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double d = x < edgeX ? static_cast<double>(edgeX - 1 - x) : static_cast<double>(x - edgeX);
					const double base = x < edgeX ? lo : hi;
					const double sign = x < edgeX ? -1.0 : 1.0;
					const double ring = ringAmp * std::cos(3.141592653589793 * d) * std::exp(-d / 5.0);   // alternating, decaying
					p.at(x, y) = base + sign * ring;
				}
			return p;
		}

		inline Plane Ramp(int w, int h, double start, double slopePerPx)
		{
			Plane p(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x) p.at(x, y) = start + slopePerPx * x;
			return p;
		}

		inline void AddTexture(Plane& p, int x0, int y0, int x1, int y1, double amp, double period)
		{
			for (int y = y0; y < y1; ++y)
				for (int x = x0; x < x1; ++x)
					p.at(x, y) += amp * std::sin(6.283185307179586 * x / period) * std::cos(6.283185307179586 * y / (period * 1.3));
		}

		// Derived IEEE-754 float32 threshold-boundary audit for StatsBlock's off-edge predicate (gx^2 + gy^2 < 0.0625 * g2max):
		// partitions block (bx, by) into pixels strictly below, strictly above, and within the float32 FMA/quantization
		// uncertainty margin of thr2 = 0.0625 * g2max. Flat or zero-gradient blocks (g2max <= 0) admit ZERO flips.
		// For blocks with m >= 1 genuine boundary pixels, checks that kOffShare and kOffLap lie strictly inside the exact
		// mathematical [min, max] interval achievable by flipping ONLY those m boundary pixels (never an unconditional pass).
		inline bool IsDerivedOffEdgeBoundaryFlip(const float* luma, int w, int h, int B, const RegionEvidence::Rect& pic,
			int gw, size_t blockIndex, int channel, double got, double ref)
		{
			(void)ref;
			if (channel != RegionEvidence::kOffLap && channel != RegionEvidence::kOffShare)
				return false;
			if (!std::isfinite(got))
				return false;
			const int bx = static_cast<int>(blockIndex % static_cast<size_t>(gw));
			const int by = static_cast<int>(blockIndex / static_cast<size_t>(gw));
			const RegionEvidence::BlockSpan sp = RegionEvidence::SpanOf(w, h, B, pic, bx, by);
			if (sp.Empty())
				return false;
			const int blockPx = (sp.x1 - sp.x0) * (sp.y1 - sp.y0);
			auto yc = [&](int x, int y) {
				const int cx = (std::max)(pic.left, (std::min)(pic.right - 1, x));
				const int cy = (std::max)(pic.top, (std::min)(pic.bottom - 1, y));
				return static_cast<double>(luma[static_cast<size_t>(cy) * static_cast<size_t>(w) + static_cast<size_t>(cx)]);
			};
			double g2max = 0.0;
			double maxAbsY = 0.0;
			for (int y = sp.y0; y < sp.y1; ++y)
				for (int x = sp.x0; x < sp.x1; ++x)
				{
					const double c = yc(x, y);
					const double l = yc(x - 1, y);
					const double r = yc(x + 1, y);
					const double u = yc(x, y - 1);
					const double d = yc(x, y + 1);
					maxAbsY = (std::max)(maxAbsY, std::fabs(c));
					const double gx = 0.5 * (r - l);
					const double gy = 0.5 * (d - u);
					g2max = (std::max)(g2max, gx * gx + gy * gy);
				}
			const double thr2 = 0.0625 * g2max;
			// Flat or near-zero-gradient blocks (g2max == 0 -> thr2 == 0): exact tolerance only, zero boundary pass-through.
			if (!(thr2 > 0.0))
				return false;
			// Float32 FMA/rounding margin on g2 and thr2 without clamping thr2 up to 1.0, capped strictly below thr2.
			const double rawMargin = 16.0 * static_cast<double>(FLT_EPSILON) * (thr2 + maxAbsY * std::sqrt(thr2));
			const double margin = (std::min)(rawMargin, 0.05 * thr2);

			int sureCount = 0;
			double sureLapSum = 0.0;
			std::vector<double> boundaryLaps;
			for (int y = sp.y0; y < sp.y1; ++y)
				for (int x = sp.x0; x < sp.x1; ++x)
				{
					const double c = yc(x, y);
					const double l = yc(x - 1, y);
					const double r = yc(x + 1, y);
					const double u = yc(x, y - 1);
					const double d = yc(x, y + 1);
					const double gx = 0.5 * (r - l);
					const double gy = 0.5 * (d - u);
					const double g2 = gx * gx + gy * gy;
					const double lap = 4.0 * c - l - r - u - d;
					const double lap2 = lap * lap;
					if (g2 < thr2 - margin)
					{
						++sureCount;
						sureLapSum += lap2;
					}
					else if (std::fabs(g2 - thr2) <= margin)
					{
						boundaryLaps.push_back(lap2);
					}
				}
			const int boundaryPx = static_cast<int>(boundaryLaps.size());
			if (boundaryPx <= 0)
				return false;
			if (channel == RegionEvidence::kOffShare)
			{
				const double minShare = static_cast<double>(sureCount) / static_cast<double>(blockPx);
				const double maxShare = static_cast<double>(sureCount + boundaryPx) / static_cast<double>(blockPx);
				return got >= minShare - 1e-4 && got <= maxShare + 1e-4;
			}
			// Exact achievable [minOffLap, maxOffLap] interval over flipping any subset of the boundaryPx pixels.
			std::sort(boundaryLaps.begin(), boundaryLaps.end());
			double minAllowed = DBL_MAX;
			double maxAllowed = 0.0;
			double prefixSmall = 0.0;
			double prefixLarge = 0.0;
			for (int k = 0; k <= boundaryPx; ++k)
			{
				if (k > 0)
				{
					prefixSmall += boundaryLaps[static_cast<size_t>(k - 1)];
					prefixLarge += boundaryLaps[static_cast<size_t>(boundaryPx - k)];
				}
				const int cnt = sureCount + k;
				const double lo = cnt > 0 ? (sureLapSum + prefixSmall) / static_cast<double>(cnt) : 0.0;
				const double hi = cnt > 0 ? (sureLapSum + prefixLarge) / static_cast<double>(cnt) : 0.0;
				minAllowed = (std::min)(minAllowed, lo);
				maxAllowed = (std::max)(maxAllowed, hi);
			}
			const double lapTol = 1e-3 * (std::max)(maxAllowed, 1.0);
			return got >= minAllowed - lapTol && got <= maxAllowed + lapTol;
		}
	}
}
