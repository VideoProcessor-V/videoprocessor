// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/colour/extended_range/ExtendedRangeStage.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>

#include <libplacebo/colorspace.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace P3CpuHotPathParityTestsNs
{
	inline std::wstring W(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}

	// =================================================================================================
	// Standalone Independent Reference Implementations for INP-01 (zero calls to production helpers)
	// =================================================================================================
	namespace Inp01Ref
	{
		inline double MedianMeanOfMiddle(std::vector<double> v)
		{
			if (v.empty())
				return 0.0;
			std::sort(v.begin(), v.end());
			const size_t n = v.size();
			return (n % 2u == 1u) ? v[n / 2u] : 0.5 * (v[n / 2u - 1u] + v[n / 2u]);
		}

		inline double MedianUpper(std::vector<double> v)
		{
			if (v.empty())
				return 0.0;
			std::sort(v.begin(), v.end());
			return v[v.size() / 2u];
		}

		inline bool RefBandEdgeBlock(const int* blk, int minStep, int maxStep)
		{
			int lo = blk[0], hi = blk[0];
			for (int i = 1; i < 64; ++i)
			{
				lo = (std::min)(lo, blk[i]);
				hi = (std::max)(hi, blk[i]);
			}
			if (hi == lo || hi - lo > 3 * maxStep)
				return false;

			int levels[64] = {}, counts[64] = {}, distinct = 0;
			for (int i = 0; i < 64; ++i)
			{
				int k = 0;
				while (k < distinct && levels[k] != blk[i])
					++k;
				if (k == distinct)
				{
					levels[distinct] = blk[i];
					counts[distinct] = 0;
					++distinct;
				}
				++counts[k];
			}
			if (distinct < 2)
				return false;

			int first = 0, second = -1;
			for (int k = 1; k < distinct; ++k)
			{
				if (counts[k] > counts[first] || (counts[k] == counts[first] && levels[k] < levels[first]))
					first = k;
			}
			for (int k = 0; k < distinct; ++k)
			{
				if (k != first && (second < 0 || counts[k] > counts[second] ||
					(counts[k] == counts[second] && levels[k] < levels[second])))
				{
					second = k;
				}
			}

			const int a = (std::min)(levels[first], levels[second]);
			const int b = (std::max)(levels[first], levels[second]);
			const int step = b - a;
			if (step < minStep || step > maxStep)
				return false;
			if (counts[first] + counts[second] < 0.6 * 64)
				return false;

			const int tol = (std::max)(1, step / 4);
			int inside = 0;
			for (int i = 0; i < 64; ++i)
				inside += (blk[i] >= a - tol && blk[i] <= b + tol) ? 1 : 0;
			if (inside < 0.85 * 64)
				return false;

			int cls[64] = {}, high = 0;
			for (int i = 0; i < 64; ++i)
			{
				cls[i] = (2 * blk[i] > a + b) ? 1 : 0;
				high += cls[i];
			}
			if (high < 8 || 64 - high < 8)
				return false;

			int major[64] = {};
			for (int y = 0; y < 8; ++y)
			{
				for (int x = 0; x < 8; ++x)
				{
					int s = 0;
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
							s += cls[(std::min)(7, (std::max)(0, y + dy)) * 8 + (std::min)(7, (std::max)(0, x + dx))];
					major[y * 8 + x] = (s >= 5) ? 1 : 0;
				}
			}

			int transitions = 0;
			for (int y = 0; y < 8; ++y)
			{
				for (int x = 0; x < 8; ++x)
				{
					if (x + 1 < 8)
						transitions += (major[y * 8 + x] != major[y * 8 + x + 1]) ? 1 : 0;
					if (y + 1 < 8)
						transitions += (major[y * 8 + x] != major[(y + 1) * 8 + x]) ? 1 : 0;
				}
			}
			return transitions <= 20;
		}

		inline double RefGridBlockiness(const std::vector<double>& steps, double& period, int axisScale)
		{
			period = 0.0;
			const int n1 = static_cast<int>(steps.size());
			const double floorCodes = static_cast<double>((std::max)(1, axisScale)) / 4.0;
			double best = 1.0;

			for (double P = 8.0; P <= n1 / 8.0 + 1e-9; P += 0.25)
			{
				const int B = static_cast<int>(std::ceil(P - 1e-9));
				std::vector<std::vector<double>> bins(static_cast<size_t>(B));
				for (int x = 0; x < n1; ++x)
				{
					const int b = (std::min)(B - 1, static_cast<int>(std::fmod(x + 0.5, P)));
					bins[static_cast<size_t>(b)].push_back(steps[static_cast<size_t>(x)]);
				}

				std::vector<double> med(static_cast<size_t>(B), 0.0);
				std::vector<char> ok(static_cast<size_t>(B), 0);
				std::vector<double> valid;
				for (int b = 0; b < B; ++b)
				{
					if (bins[static_cast<size_t>(b)].size() >= 6u)
					{
						ok[static_cast<size_t>(b)] = 1;
						med[static_cast<size_t>(b)] = MedianMeanOfMiddle(bins[static_cast<size_t>(b)]);
						valid.push_back(med[static_cast<size_t>(b)]);
					}
				}
				if (valid.size() < 6u)
					continue;

				const double inner = MedianMeanOfMiddle(valid);
				std::vector<double> ex(static_cast<size_t>(B), 0.0);
				for (int b = 0; b < B; ++b)
				{
					if (ok[static_cast<size_t>(b)])
						ex[static_cast<size_t>(b)] = (std::max)(0.0, med[static_cast<size_t>(b)] - inner);
				}

				auto windowSum = [&](int b0, int width, double& outSum) -> bool {
					outSum = 0.0;
					for (int j = 0; j < width; ++j)
					{
						const int k = (b0 + j) % B;
						if (!ok[static_cast<size_t>(k)])
							return false;
						outSum += ex[static_cast<size_t>(k)];
					}
					return true;
				};

				for (int W = 1; W <= 3; ++W)
				{
					for (int b = 0; b < B; ++b)
					{
						double win = 0.0;
						if (!windowSum(b, W, win) || win <= 0.0)
							continue;
						const double side = (std::max)(
							ex[static_cast<size_t>((b - 1 + B) % B)],
							ex[static_cast<size_t>((b + W) % B)]);
						if (side > 0.5 * win)
							continue;

						double other = 0.0;
						for (int b2 = 0; b2 < B; ++b2)
						{
							const int d = (std::min)((b2 - b + B) % B, (b - b2 + B) % B);
							double w2 = 0.0;
							if (d > W && windowSum(b2, W, w2))
								other = (std::max)(other, w2);
						}
						const double ratio = (inner + (std::max)(0.0, win - other) + floorCodes) / (inner + floorCodes);
						if (ratio <= best)
							continue;

						int repeats = 0, strong = 0, last = INT_MIN;
						double sum = 0.0;
						for (int x = 0; x < n1; ++x)
						{
							const int bx = (std::min)(B - 1, static_cast<int>(std::fmod(x + 0.5, P)));
							const int d = (bx - b + B) % B;
							if (d >= W)
								continue;
							const int k = static_cast<int>(std::floor((x + 0.5 - b) / P));
							if (k != last)
							{
								if (last != INT_MIN)
								{
									++repeats;
									strong += (sum >= 0.5 * win) ? 1 : 0;
								}
								last = k;
								sum = 0.0;
							}
							sum += steps[static_cast<size_t>(x)] - inner;
						}
						if (last != INT_MIN)
						{
							++repeats;
							strong += (sum >= 0.5 * win) ? 1 : 0;
						}
						if (repeats < 6 || strong < 0.75 * repeats)
							continue;

						best = ratio;
						period = P;
					}
				}
			}
			return best;
		}

		inline VpUnit::CodingEvidence::TileMeasure RefMeasureTile(const float* luma, int stride, int n, int codeMaximum)
		{
			VpUnit::CodingEvidence::TileMeasure out;
			const int codes = (std::max)(1, codeMaximum);
			const int axisScale = (codes >= 1023)
				? (std::max)(1, static_cast<int>(static_cast<double>(static_cast<uint32_t>(codes) + 1u) / 1024.0))
				: 1;

			std::vector<int> c(static_cast<size_t>(n) * static_cast<size_t>(n));
			for (int y = 0; y < n; ++y)
			{
				for (int x = 0; x < n; ++x)
				{
					const int q = static_cast<int>(std::lround(luma[static_cast<size_t>(y) * static_cast<size_t>(stride) + static_cast<size_t>(x)] * codes));
					c[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x)] = (std::min)(codes, (std::max)(0, q));
				}
			}

			out.histogram.assign(static_cast<size_t>(codes) + 1u, 0u);
			for (int v : c)
				++out.histogram[static_cast<size_t>(v)];

			double g8[8] = {}, g16[16] = {};
			double count8[8] = {}, count16[16] = {};
			for (int y = 0; y < n; ++y)
			{
				for (int x = 0; x + 1 < n; ++x)
				{
					const double h = std::abs(c[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x + 1)] -
						c[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x)]);
					const double v = std::abs(c[static_cast<size_t>(x + 1) * static_cast<size_t>(n) + static_cast<size_t>(y)] -
						c[static_cast<size_t>(x) * static_cast<size_t>(n) + static_cast<size_t>(y)]);
					g8[x % 8] += h + v;
					count8[x % 8] += 2.0;
					g16[x % 16] += h + v;
					count16[x % 16] += 2.0;
				}
			}

			double inner8 = 0.0, inner16 = 0.0;
			for (int p = 0; p < 7; ++p)
				inner8 += g8[p] / (std::max)(1.0, count8[p]);
			inner8 /= 7.0;
			for (int p = 0; p < 15; ++p)
			{
				if (p != 7)
					inner16 += g16[p] / (std::max)(1.0, count16[p]);
			}
			inner16 /= 14.0;
			const double edge8 = g8[7] / (std::max)(1.0, count8[7]);
			const double edge16 = g16[15] / (std::max)(1.0, count16[15]);
			const double floorCodes = 0.25 * axisScale;
			out.blockiness = (std::max)((edge8 + floorCodes) / (inner8 + floorCodes), (edge16 + floorCodes) / (inner16 + floorCodes));
			out.gradient = inner8;

			int blocks = 0, bandEdges = 0, flat = 0;
			const int minStep = (codes >= 1023) ? 2 * axisScale : 1;
			const int maxStep = 8 * axisScale;
			for (int by = 0; by + 8 <= n; by += 8)
			{
				for (int bx = 0; bx + 8 <= n; bx += 8)
				{
					int lo = codes, hi = 0;
					for (int y = 0; y < 8; ++y)
						for (int x = 0; x < 8; ++x)
						{
							const int v = c[static_cast<size_t>(by + y) * static_cast<size_t>(n) + static_cast<size_t>(bx + x)];
							lo = (std::min)(lo, v);
							hi = (std::max)(hi, v);
						}
					++blocks;
					if (hi == lo)
					{
						++flat;
						continue;
					}
					bool twoLevels = true;
					for (int y = 0; y < 8 && twoLevels; ++y)
						for (int x = 0; x < 8; ++x)
						{
							const int v = c[static_cast<size_t>(by + y) * static_cast<size_t>(n) + static_cast<size_t>(bx + x)];
							if (v != lo && v != hi)
							{
								twoLevels = false;
								break;
							}
						}
					if (twoLevels && hi - lo <= maxStep && hi - lo >= minStep)
					{
						++flat;
						++bandEdges;
					}
					else if (twoLevels && hi - lo <= maxStep)
					{
						++flat;
					}
				}
			}
			out.blocks = blocks;
			out.bandEdges = bandEdges;
			out.flatBlocks = flat;

			const int signalBits = (std::max)(1, static_cast<int>(std::lround(std::log2(codes + 1.0))));
			const int flatRange = 1 << (std::max)(0, signalBits - 5);
			const bool axisDepth = signalBits >= 10;
			const int bandMax = axisDepth ? 8 * axisScale : (std::max)(2, 1 << (std::max)(0, signalBits - 7));
			const int bandMin = axisDepth ? 2 * axisScale : 1;
			out.flatHistogram.assign(static_cast<size_t>(codes) + 1u, 0u);
			int robustEdges = 0;
			int block[64] = {};
			for (int by = 0; by + 8 <= n; by += 8)
			{
				for (int bx = 0; bx + 8 <= n; bx += 8)
				{
					int lo = codes, hi = 0;
					for (int y = 0; y < 8; ++y)
						for (int x = 0; x < 8; ++x)
						{
							const int v = c[static_cast<size_t>(by + y) * static_cast<size_t>(n) + static_cast<size_t>(bx + x)];
							block[y * 8 + x] = v;
							lo = (std::min)(lo, v);
							hi = (std::max)(hi, v);
						}
					if (hi - lo <= flatRange)
					{
						for (int i = 0; i < 64; ++i)
							++out.flatHistogram[static_cast<size_t>(block[i])];
					}
					if (RefBandEdgeBlock(block, bandMin, bandMax))
						++robustEdges;
				}
			}
			out.bandEdgesRobust = robustEdges;

			const size_t stepLen = n > 1 ? static_cast<size_t>(n - 1) : 0u;
			std::vector<double> stepsH(stepLen, 0.0), stepsV(stepLen, 0.0);
			double signedH = 0.0, signedV = 0.0;
			for (int y = 0; y < n; ++y)
			{
				for (int x = 0; x + 1 < n; ++x)
				{
					const int dh = c[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x + 1)] -
						c[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x)];
					const int dv = c[static_cast<size_t>(x + 1) * static_cast<size_t>(n) + static_cast<size_t>(y)] -
						c[static_cast<size_t>(x) * static_cast<size_t>(n) + static_cast<size_t>(y)];
					stepsH[static_cast<size_t>(x)] += std::abs(dh);
					stepsV[static_cast<size_t>(x)] += std::abs(dv);
					signedH += dh;
					signedV += dv;
				}
			}
			for (int x = 0; x + 1 < n; ++x)
			{
				stepsH[static_cast<size_t>(x)] /= n;
				stepsV[static_cast<size_t>(x)] /= n;
			}

			double periodH = 0.0, periodV = 0.0;
			const double gridH = RefGridBlockiness(stepsH, periodH, axisScale);
			const double gridV = RefGridBlockiness(stepsV, periodV, axisScale);

			auto isStaircase = [&](const std::vector<double>& steps, double signedSum) -> bool {
				double total = 0.0;
				for (double v : steps)
					total += v;
				if (total <= 0.0)
					return false;
				const double med = MedianUpper(steps);
				const double meanStep = total / steps.size();
				const double coherence = std::fabs(signedSum) / (total * n);
				return med <= 0.1 * meanStep && coherence > 0.9;
			};

			const double usedH = isStaircase(stepsH, signedH) ? 1.0 : gridH;
			const double usedV = isStaircase(stepsV, signedV) ? 1.0 : gridV;
			out.blockinessRobust = (std::max)(usedH, usedV);
			out.blockPeriod = usedH >= usedV ? periodH : periodV;
			return out;
		}

		inline void AssertTileMeasureParity(
			const VpUnit::CodingEvidence::TileMeasure& want,
			const VpUnit::CodingEvidence::TileMeasure& got,
			const std::string& label)
		{
			const std::wstring wlabel = W(label);
			Assert::AreEqual(want.histogram.size(), got.histogram.size(), wlabel.c_str());
			Assert::IsTrue(want.histogram == got.histogram, wlabel.c_str());
			Assert::AreEqual(want.flatHistogram.size(), got.flatHistogram.size(), wlabel.c_str());
			Assert::IsTrue(want.flatHistogram == got.flatHistogram, wlabel.c_str());
			Assert::AreEqual(want.blocks, got.blocks, wlabel.c_str());
			Assert::AreEqual(want.bandEdges, got.bandEdges, wlabel.c_str());
			Assert::AreEqual(want.flatBlocks, got.flatBlocks, wlabel.c_str());
			Assert::AreEqual(want.bandEdgesRobust, got.bandEdgesRobust, wlabel.c_str());
			Assert::AreEqual(want.blockiness, got.blockiness, 1e-12, wlabel.c_str());
			Assert::AreEqual(want.gradient, got.gradient, 1e-12, wlabel.c_str());
			Assert::AreEqual(want.blockinessRobust, got.blockinessRobust, 1e-12, wlabel.c_str());
			Assert::AreEqual(want.blockPeriod, got.blockPeriod, 1e-12, wlabel.c_str());
		}
	}

	// =================================================================================================
	// Standalone Independent Dense 8x8 DLT Reference Solver for MOT-01
	// =================================================================================================
	namespace Mot01Ref
	{
		inline bool RefFiniteBits(double v)
		{
			uint64_t u = 0;
			std::memcpy(&u, &v, sizeof(u));
			return (u & 0x7FF0000000000000ull) != 0x7FF0000000000000ull;
		}

		inline bool RefCollinear(double x0, double y0, double x1, double y1, double x2, double y2)
		{
			const double ux = x1 - x0, uy = y1 - y0;
			const double vx = x2 - x0, vy = y2 - y0;
			const double d01 = ux * ux + uy * uy;
			const double d02 = vx * vx + vy * vy;
			const double d12 = (ux - vx) * (ux - vx) + (uy - vy) * (uy - vy);
			const double ext2 = (std::max)(d01, (std::max)(d02, d12));
			if (!(ext2 > 0.0))
				return true;
			const double cross = ux * vy - uy * vx;
			return !(std::fabs(cross) > 1e-9 * ext2);
		}

		inline bool RefSolve8x8(double a[64], double b[8], double relTiny)
		{
			double maxAbs = 0.0;
			for (int i = 0; i < 64; ++i)
				maxAbs = (std::max)(maxAbs, std::fabs(a[i]));
			if (!(maxAbs > 0.0) || !std::isfinite(maxAbs))
				return false;

			for (int c = 0; c < 8; ++c)
			{
				int piv = c;
				double best = std::fabs(a[c * 8 + c]);
				for (int r = c + 1; r < 8; ++r)
				{
					const double v = std::fabs(a[r * 8 + c]);
					if (v > best)
					{
						best = v;
						piv = r;
					}
				}
				if (!(best > relTiny * maxAbs))
					return false;
				if (piv != c)
				{
					for (int k = 0; k < 8; ++k)
						std::swap(a[c * 8 + k], a[piv * 8 + k]);
					std::swap(b[c], b[piv]);
				}
				for (int r = c + 1; r < 8; ++r)
				{
					const double f = a[r * 8 + c] / a[c * 8 + c];
					if (f == 0.0)
						continue;
					for (int k = c; k < 8; ++k)
						a[r * 8 + k] -= f * a[c * 8 + k];
					b[r] -= f * b[c];
				}
			}

			for (int r = 7; r >= 0; --r)
			{
				double s = b[r];
				for (int k = r + 1; k < 8; ++k)
					s -= a[r * 8 + k] * b[k];
				b[r] = s / a[r * 8 + r];
				if (!std::isfinite(b[r]))
					return false;
			}
			return true;
		}

		inline void RefMul3x3(const double a[9], const double b[9], double out[9])
		{
			double tmp[9] = {};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					tmp[r * 3 + c] = a[r * 3 + 0] * b[0 * 3 + c] + a[r * 3 + 1] * b[1 * 3 + c] + a[r * 3 + 2] * b[2 * 3 + c];
			for (int i = 0; i < 9; ++i)
				out[i] = tmp[i];
		}

		inline bool RefSolveHomography(const CameraModel::Sample* s, int n, bool minimal, double scale, CameraModel::Params& out)
		{
			if (s == nullptr || (minimal ? n != 4 : n < 4) || n <= 0)
				return false;
			if (minimal)
			{
				for (int i = 0; i < 4; ++i)
					if (!std::isfinite(s[i].x) || !std::isfinite(s[i].y) || !std::isfinite(s[i].dx) || !std::isfinite(s[i].dy))
						return false;
			}

			std::vector<double> sx(static_cast<size_t>(n)), sy(static_cast<size_t>(n));
			std::vector<double> dx(static_cast<size_t>(n)), dy(static_cast<size_t>(n)), w(static_cast<size_t>(n));
			double sumW = 0.0, maxCoord = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const size_t idx = static_cast<size_t>(i);
				sx[idx] = s[i].x;
				sy[idx] = s[i].y;
				dx[idx] = s[i].x + s[i].dx;
				dy[idx] = s[i].y + s[i].dy;
				w[idx] = minimal ? 1.0 : (s[i].w > 0.0 ? s[i].w : 0.0);
				if (!RefFiniteBits(sx[idx]) || !RefFiniteBits(sy[idx]) || !RefFiniteBits(dx[idx]) ||
					!RefFiniteBits(dy[idx]) || !RefFiniteBits(w[idx]))
				{
					return false;
				}
				if (w[idx] > 0.0)
				{
					sumW += w[idx];
					const double mc = (std::max)((std::max)(std::fabs(sx[idx]), std::fabs(sy[idx])),
						(std::max)(std::fabs(dx[idx]), std::fabs(dy[idx])));
					maxCoord = (std::max)(maxCoord, mc);
				}
			}
			if (!(sumW > 1e-300) || !std::isfinite(sumW))
				return false;

			double scx = 0.0, scy = 0.0, dcx = 0.0, dcy = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const size_t idx = static_cast<size_t>(i);
				if (!(w[idx] > 0.0))
					continue;
				scx += w[idx] * sx[idx];
				scy += w[idx] * sy[idx];
				dcx += w[idx] * dx[idx];
				dcy += w[idx] * dy[idx];
			}
			scx /= sumW;
			scy /= sumW;
			dcx /= sumW;
			dcy /= sumW;

			double ms = 0.0, md = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const size_t idx = static_cast<size_t>(i);
				if (!(w[idx] > 0.0))
					continue;
				ms += w[idx] * std::sqrt((sx[idx] - scx) * (sx[idx] - scx) + (sy[idx] - scy) * (sy[idx] - scy));
				md += w[idx] * std::sqrt((dx[idx] - dcx) * (dx[idx] - dcx) + (dy[idx] - dcy) * (dy[idx] - dcy));
			}
			ms /= sumW;
			md /= sumW;
			const double spreadTol = (std::max)(1e-6 * scale, 1e-12 * maxCoord);
			if (!(ms > spreadTol) || !(md > spreadTol))
				return false;

			const double root2 = std::sqrt(2.0);
			const double ss = root2 / ms;
			const double ds = root2 / md;

			std::vector<double> X(static_cast<size_t>(n)), Y(static_cast<size_t>(n));
			std::vector<double> U(static_cast<size_t>(n)), V(static_cast<size_t>(n));
			for (int i = 0; i < n; ++i)
			{
				const size_t idx = static_cast<size_t>(i);
				X[idx] = (sx[idx] - scx) * ss;
				Y[idx] = (sy[idx] - scy) * ss;
				U[idx] = (dx[idx] - dcx) * ds;
				V[idx] = (dy[idx] - dcy) * ds;
			}

			double sol[8] = {};
			if (minimal)
			{
				for (int i = 0; i < 4; ++i)
					for (int j = i + 1; j < 4; ++j)
						for (int k = j + 1; k < 4; ++k)
							if (RefCollinear(X[i], Y[i], X[j], Y[j], X[k], Y[k]) ||
								RefCollinear(U[i], V[i], U[j], V[j], U[k], V[k]))
							{
								return false;
							}
				double mat[64] = {};
				for (int i = 0; i < 4; ++i)
				{
					double* r1 = mat + (2 * i) * 8;
					double* r2 = mat + (2 * i + 1) * 8;
					r1[0] = X[i]; r1[1] = Y[i]; r1[2] = 1.0;
					r1[6] = -U[i] * X[i]; r1[7] = -U[i] * Y[i];
					r2[3] = X[i]; r2[4] = Y[i]; r2[5] = 1.0;
					r2[6] = -V[i] * X[i]; r2[7] = -V[i] * Y[i];
					sol[2 * i] = U[i];
					sol[2 * i + 1] = V[i];
				}
				if (!RefSolve8x8(mat, sol, 1e-11))
					return false;
			}
			else
			{
				double nrm[64] = {};
				double rhs[8] = {};
				for (int i = 0; i < n; ++i)
				{
					const size_t idx = static_cast<size_t>(i);
					if (!(w[idx] > 0.0))
						continue;
					const double r1[8] = { X[idx], Y[idx], 1.0, 0.0, 0.0, 0.0, -U[idx] * X[idx], -U[idx] * Y[idx] };
					const double r2[8] = { 0.0, 0.0, 0.0, X[idx], Y[idx], 1.0, -V[idx] * X[idx], -V[idx] * Y[idx] };
					for (int p = 0; p < 8; ++p)
					{
						for (int q = 0; q < 8; ++q)
							nrm[p * 8 + q] += w[idx] * (r1[p] * r1[q] + r2[p] * r2[q]);
						rhs[p] += w[idx] * (r1[p] * U[idx] + r2[p] * V[idx]);
					}
				}
				for (int p = 0; p < 8; ++p)
					sol[p] = rhs[p];
				if (!RefSolve8x8(nrm, sol, 1e-11))
					return false;
			}

			const double hn[9] = { sol[0], sol[1], sol[2], sol[3], sol[4], sol[5], sol[6], sol[7], 1.0 };
			const double ts[9] = { ss, 0.0, -ss * scx, 0.0, ss, -ss * scy, 0.0, 0.0, 1.0 };
			const double tdi[9] = { 1.0 / ds, 0.0, dcx, 0.0, 1.0 / ds, dcy, 0.0, 0.0, 1.0 };
			double t[9] = {}, h[9] = {};
			RefMul3x3(hn, ts, t);
			RefMul3x3(tdi, t, h);

			double maxH = 0.0;
			for (int i = 0; i < 9; ++i)
			{
				if (!std::isfinite(h[i]))
					return false;
				maxH = (std::max)(maxH, std::fabs(h[i]));
			}
			if (!(std::fabs(h[8]) > 1e-12 * maxH))
				return false;
			const double inv8 = 1.0 / h[8];
			for (int i = 0; i < 9; ++i)
				h[i] *= inv8;
			h[8] = 1.0;
			for (int i = 0; i < 9; ++i)
				if (!std::isfinite(h[i]))
					return false;

			out.type = CameraModel::ModelType::Homography;
			for (int i = 0; i < 9; ++i)
				out.h[i] = h[i];
			return true;
		}

		// Negative-control helper: unnormalized raw-pixel normal-equations DLT (skips Hartley normalization).
		inline bool NaiveUnnormalizedWeightedDlt(const CameraModel::Sample* s, int n, CameraModel::Params& out)
		{
			double nrm[64] = {};
			double sol[8] = {};
			for (int i = 0; i < n; ++i)
			{
				if (!(s[i].w > 0.0))
					continue;
				const double X = s[i].x, Y = s[i].y;
				const double U = X + s[i].dx, V = Y + s[i].dy;
				const double r1[8] = { X, Y, 1.0, 0.0, 0.0, 0.0, -U * X, -U * Y };
				const double r2[8] = { 0.0, 0.0, 0.0, X, Y, 1.0, -V * X, -V * Y };
				for (int p = 0; p < 8; ++p)
				{
					for (int q = 0; q < 8; ++q)
						nrm[p * 8 + q] += s[i].w * (r1[p] * r1[q] + r2[p] * r2[q]);
					sol[p] += s[i].w * (r1[p] * U + r2[p] * V);
				}
			}
			if (!RefSolve8x8(nrm, sol, 1e-11))
				return false;
			out.type = CameraModel::ModelType::Homography;
			for (int i = 0; i < 8; ++i)
				out.h[i] = sol[i];
			out.h[8] = 1.0;
			return true;
		}
	}

	// =================================================================================================
	// Suite 1: INP-01 — CodingEvidence::MeasureTile, GridBlockiness, Serialise/Deserialise
	// =================================================================================================
	TEST_CLASS(P3CodingEvidenceParityTests)
	{
	public:
		TEST_METHOD(MeasureTileAndGridBlockinessBitExactAcrossBitDepthsPeriodsAndStrides)
		{
			const int bitDepthMaxima[3] = { 255, 1023, 4095 };
			const int gridPeriods[4] = { 8, 12, 16, 24 };

			for (int codeMax : bitDepthMaxima)
			{
				const int axisScale = codeMax >= 1023 ? (codeMax + 1) / 1024 : 1;

				// 1. Flat tile (n = 64).
				{
					const int n = 64;
					std::vector<float> flat(static_cast<size_t>(n * n), 0.375f);
					const auto want = Inp01Ref::RefMeasureTile(flat.data(), n, n, codeMax);
					const auto got = VpUnit::CodingEvidence::MeasureTile(flat.data(), n, n, codeMax);
					Inp01Ref::AssertTileMeasureParity(want, got, "flat codeMax=" + std::to_string(codeMax));
					Assert::AreEqual(1.0, got.blockiness, 1e-12);
					Assert::AreEqual(1.0, got.blockinessRobust, 1e-12);
					Assert::AreEqual(0.0, got.blockPeriod, 1e-12);
					Assert::AreEqual(0.0, got.gradient, 1e-12);
				}

				// 2. Synthetic periodic coded grids: 8px, 12px, 16px, 24px (n = 256 so n1 / 8.0 = 31.875 >= 24.0).
				for (int P : gridPeriods)
				{
					const int n = 256;
					std::vector<float> grid(static_cast<size_t>(n * n), 0.0f);
					for (int y = 0; y < n; ++y)
					{
						for (int x = 0; x < n; ++x)
						{
							const int bx = x / P;
							const int by = y / P;
							// Bidirectional sign-alternating block offsets + subtle intra-block texture -> strong periodic grid, non-staircase.
							const int blockStep = ((bx * 5 + by * 3) % 5 - 2) * (12 * axisScale);
							const int micro = ((x + y) & 1) * axisScale;
							const int code = (std::min)(codeMax, (std::max)(0, codeMax / 2 + blockStep + micro));
							grid[static_cast<size_t>(y * n + x)] = static_cast<float>(code) / static_cast<float>(codeMax);
						}
					}

					const auto want = Inp01Ref::RefMeasureTile(grid.data(), n, n, codeMax);
					const auto got = VpUnit::CodingEvidence::MeasureTile(grid.data(), n, n, codeMax);
					Inp01Ref::AssertTileMeasureParity(want, got,
						"grid P=" + std::to_string(P) + " codeMax=" + std::to_string(codeMax));
					Assert::IsTrue(got.blockinessRobust > 1.5,
						W("Periodic coded grid P=" + std::to_string(P) + " must detect > 1.5").c_str());
					Assert::AreEqual(static_cast<double>(P), got.blockPeriod, 1e-12);

					// Direct GridBlockiness parity on synthetic 1D step profile with non-integerupscaled phase spread.
					std::vector<double> steps1d(static_cast<size_t>(n - 1), 0.5 * axisScale);
					for (int x = P - 1; x < n - 1; x += P)
					{
						steps1d[static_cast<size_t>(x)] = 14.0 * axisScale;
						if (x + 1 < n - 1)
							steps1d[static_cast<size_t>(x + 1)] = 6.0 * axisScale;
					}
					double refPer = -1.0, prodPer = -1.0;
					const double refGb = Inp01Ref::RefGridBlockiness(steps1d, refPer, axisScale);
					const double prodGb = VpUnit::CodingEvidence::GridBlockiness(steps1d, prodPer, axisScale);
					Assert::AreEqual(refGb, prodGb, 1e-12);
					Assert::AreEqual(refPer, prodPer, 1e-12);
					Assert::IsTrue(prodGb > 1.5);
				}

				// 3. Band-edge 8x8 blocks + non-square stride (stride > n) with out-of-range poison padding.
				{
					const int n = 96;
					const int stride = 113;
					std::vector<float> contig(static_cast<size_t>(n * n), 0.0f);
					std::vector<float> strided(static_cast<size_t>(n * stride), -999.0f);
					const int baseCode = codeMax / 3;
					const int stepCode = (codeMax >= 1023) ? (4 * axisScale) : 2;
					for (int y = 0; y < n; ++y)
					{
						for (int x = 0; x < n; ++x)
						{
							const bool upperHalf = ((y % 8) >= 4);
							const int code = baseCode + (upperHalf ? stepCode : 0) + (((x / 16 + y / 16) & 1) * stepCode);
							const float v = static_cast<float>((std::min)(codeMax, code)) / static_cast<float>(codeMax);
							contig[static_cast<size_t>(y * n + x)] = v;
							strided[static_cast<size_t>(y * stride + x)] = v;
						}
						for (int pad = n; pad < stride; ++pad)
							strided[static_cast<size_t>(y * stride + pad)] = (pad & 1) ? 999.0f : -999.0f;
					}

					const auto want = Inp01Ref::RefMeasureTile(strided.data(), stride, n, codeMax);
					const auto gotStrided = VpUnit::CodingEvidence::MeasureTile(strided.data(), stride, n, codeMax);
					const auto gotContig = VpUnit::CodingEvidence::MeasureTile(contig.data(), n, n, codeMax);
					Inp01Ref::AssertTileMeasureParity(want, gotStrided, "strided codeMax=" + std::to_string(codeMax));
					Inp01Ref::AssertTileMeasureParity(gotContig, gotStrided, "contig-vs-strided codeMax=" + std::to_string(codeMax));
					Assert::IsTrue(gotStrided.bandEdges > 0 && gotStrided.bandEdgesRobust > 0);
				}

				// 4. Small edge tiles (n = 16, n = 8) and short/empty GridBlockiness vectors.
				for (int smallN : { 16, 8 })
				{
					std::vector<float> edge(static_cast<size_t>(smallN * smallN), 0.0f);
					for (int i = 0; i < smallN * smallN; ++i)
						edge[static_cast<size_t>(i)] = static_cast<float>((i * 17) % (codeMax + 1)) / static_cast<float>(codeMax);
					const auto want = Inp01Ref::RefMeasureTile(edge.data(), smallN, smallN, codeMax);
					const auto got = VpUnit::CodingEvidence::MeasureTile(edge.data(), smallN, smallN, codeMax);
					Inp01Ref::AssertTileMeasureParity(want, got, "smallN=" + std::to_string(smallN));
					Assert::AreEqual(1.0, got.blockinessRobust, 1e-12);
					Assert::AreEqual(0.0, got.blockPeriod, 1e-12);
				}
			}

			double emptyPeriod = 99.0;
			Assert::AreEqual(1.0, VpUnit::CodingEvidence::GridBlockiness(std::vector<double>(), emptyPeriod, 1), 1e-12);
			Assert::AreEqual(0.0, emptyPeriod, 1e-12);
		}

		TEST_METHOD(StaircaseGradientRejectedWhilePeriodicCodedGridDetected)
		{
			// Mandatory In-Test Negative Control (Rule 3):
			// A slow monotonic quantization ramp with a +4-code step every 12 px has an exact 12-px periodic
			// boundary signature that fools a naive period-only detector (GridBlockiness > 1.5), whereas
			// MeasureTile's monotonic-staircase veto rejects it to 1.0 while keeping true sign-alternating 12-px block coding > 1.5!
			const int n = 128;
			const int codeMax = 1023;
			const int period = 12;

			std::vector<float> staircaseTile(static_cast<size_t>(n * n), 0.0f);
			std::vector<float> codedGridTile(static_cast<size_t>(n * n), 0.0f);
			std::vector<double> staircaseStepsH(static_cast<size_t>(n - 1), 0.0);

			for (int y = 0; y < n; ++y)
			{
				for (int x = 0; x < n; ++x)
				{
					const int stairCode = 200 + (x / period) * 4;
					const int gridCode = 200 + (((x / period) & 1) ? 4 : 0);
					staircaseTile[static_cast<size_t>(y * n + x)] = static_cast<float>(stairCode) / static_cast<float>(codeMax);
					codedGridTile[static_cast<size_t>(y * n + x)] = static_cast<float>(gridCode) / static_cast<float>(codeMax);
				}
			}
			for (int x = 0; x + 1 < n; ++x)
			{
				const int c0 = 200 + (x / period) * 4;
				const int c1 = 200 + ((x + 1) / period) * 4;
				staircaseStepsH[static_cast<size_t>(x)] = static_cast<double>(std::abs(c1 - c0));
			}

			// 1. Negative control: un-vetoed 1D period search on the staircase steps DOES fire (> 1.5 at period 12).
			double naivePeriod = 0.0;
			const double naiveStaircaseScore = VpUnit::CodingEvidence::GridBlockiness(staircaseStepsH, naivePeriod, 1);
			Assert::IsTrue(naiveStaircaseScore > 1.5,
				L"Negative control failed: raw periodic step profile must trigger > 1.5 without staircase veto");
			Assert::AreEqual(static_cast<double>(period), naivePeriod, 1e-12);

			// 2. MeasureTile rejects monotonic staircase to exact 1.0 (period matches reference).
			const auto stairRef = Inp01Ref::RefMeasureTile(staircaseTile.data(), n, n, codeMax);
			const auto stairProd = VpUnit::CodingEvidence::MeasureTile(staircaseTile.data(), n, n, codeMax);
			Inp01Ref::AssertTileMeasureParity(stairRef, stairProd, "staircase-gradient");
			Assert::AreEqual(1.0, stairProd.blockinessRobust, 1e-12, L"Staircase gradient must be vetoed to 1.0");
			Assert::AreEqual(stairRef.blockPeriod, stairProd.blockPeriod, 1e-12);

			// 3. Same-period sign-alternating coded grid is NOT vetoed and detects > 1.5 at period 12.
			const auto gridRef = Inp01Ref::RefMeasureTile(codedGridTile.data(), n, n, codeMax);
			const auto gridProd = VpUnit::CodingEvidence::MeasureTile(codedGridTile.data(), n, n, codeMax);
			Inp01Ref::AssertTileMeasureParity(gridRef, gridProd, "true-coded-grid");
			Assert::IsTrue(gridProd.blockinessRobust > 1.5, L"True periodic coded grid must read > 1.5");
			Assert::AreEqual(static_cast<double>(period), gridProd.blockPeriod, 1e-12);
		}

		TEST_METHOD(BackToBackSizeAndBitDepthTransitionsShowZeroScratchContaminationAndSerialiseRoundTrips)
		{
			struct CaseSpec
			{
				int n;
				int codeMax;
				int pattern;
			};
			// Deliberately bounce n (64 -> 128 -> 32 -> 128 -> 256 -> 16 -> 8 -> 128) and codeMax (255 -> 4095 -> 1023)
			// to catch any leftover data or un-zeroed counters in thread_local scratch buffers!
			const CaseSpec sequence[] = {
				{ 64, 255, 0 },
				{ 128, 4095, 1 },
				{ 32, 1023, 2 },
				{ 128, 255, 3 },
				{ 256, 1023, 1 },
				{ 16, 4095, 0 },
				{ 8, 255, 2 },
				{ 128, 1023, 1 },
				{ 64, 4095, 3 },
				{ 128, 255, 0 }
			};

			struct ThreadJoinGuard
			{
				std::thread t;
				ThreadJoinGuard() = default;
				~ThreadJoinGuard() { if (t.joinable()) t.join(); }
				ThreadJoinGuard(const ThreadJoinGuard&) = delete;
				ThreadJoinGuard& operator=(const ThreadJoinGuard&) = delete;
			};
			constexpr size_t kSeqCount = sizeof(sequence) / sizeof(sequence[0]);
			auto collectSequence = [&](uint32_t seedBias,
				std::vector<VpUnit::CodingEvidence::TileMeasure>* outWant,
				std::vector<VpUnit::CodingEvidence::TileMeasure>* outGot) {
				if (outWant) outWant->clear();
				if (outGot) outGot->clear();
				for (size_t idx = 0; idx < kSeqCount; ++idx)
				{
					const CaseSpec& cs = sequence[idx];
					const int stride = cs.n + 7;
					std::vector<float> buf(static_cast<size_t>(cs.n * stride), 77.0f);
					for (int y = 0; y < cs.n; ++y)
					{
						for (int x = 0; x < cs.n; ++x)
						{
							int code = 0;
							if (cs.pattern == 0)
							{
								// 8px coded block grid
								code = cs.codeMax / 2 + ((((x / 8) + (y / 8) + static_cast<int>(seedBias)) & 1) ? (cs.codeMax / 12) : -(cs.codeMax / 12));
							}
							else if (cs.pattern == 1)
							{
								// 16px upscaled coded grid + mild intra-block variation
								code = cs.codeMax / 2 + (((x / 16) * 3 - (y / 16) * 2) % 5) * (cs.codeMax / 20) + ((x ^ y) & 1);
							}
							else if (cs.pattern == 2)
							{
								// Pseudo-random texture
								const uint32_t h = static_cast<uint32_t>(x * 73856093u ^ y * 19349663u ^ (seedBias + static_cast<uint32_t>(idx)) * 83492791u);
								code = static_cast<int>(h % static_cast<uint32_t>(cs.codeMax + 1));
							}
							else
							{
								// Flat + isolated 8x8 band edges
								code = cs.codeMax / 4 + (((y / 4) & 1) ? (std::max)(2, cs.codeMax / 256) : 0);
							}
							code = (std::min)(cs.codeMax, (std::max)(0, code));
							buf[static_cast<size_t>(y * stride + x)] = static_cast<float>(code) / static_cast<float>(cs.codeMax);
						}
					}

					const auto want = Inp01Ref::RefMeasureTile(buf.data(), stride, cs.n, cs.codeMax);
					const auto got = VpUnit::CodingEvidence::MeasureTile(buf.data(), stride, cs.n, cs.codeMax);
					if (outWant) outWant->push_back(want);
					if (outGot) outGot->push_back(got);
				}
			};

			auto assertSequenceParity = [&](const std::vector<VpUnit::CodingEvidence::TileMeasure>& wantBatch,
				const std::vector<VpUnit::CodingEvidence::TileMeasure>& gotBatch, const std::string& prefix) {
				Assert::AreEqual(kSeqCount, wantBatch.size());
				Assert::AreEqual(kSeqCount, gotBatch.size());
				for (size_t idx = 0; idx < kSeqCount; ++idx)
				{
					const CaseSpec& cs = sequence[idx];
					Inp01Ref::AssertTileMeasureParity(wantBatch[idx], gotBatch[idx],
						prefix + "#seq#" + std::to_string(idx) + " n=" + std::to_string(cs.n) + " max=" + std::to_string(cs.codeMax));
				}
			};

			auto assertBitExactBatch = [](const std::vector<VpUnit::CodingEvidence::TileMeasure>& a,
				const std::vector<VpUnit::CodingEvidence::TileMeasure>& b, const std::string& label) {
				Assert::AreEqual(a.size(), b.size());
				for (size_t i = 0; i < a.size(); ++i)
				{
					Inp01Ref::AssertTileMeasureParity(a[i], b[i], label + "#" + std::to_string(i));
					Assert::AreEqual(a[i].blockiness, b[i].blockiness, 0.0);
					Assert::AreEqual(a[i].gradient, b[i].gradient, 0.0);
					Assert::AreEqual(a[i].blockinessRobust, b[i].blockinessRobust, 0.0);
					Assert::AreEqual(a[i].blockPeriod, b[i].blockPeriod, 0.0);
				}
				Assert::IsTrue(VpUnit::CodingEvidence::Serialise(a, 128, 1023) == VpUnit::CodingEvidence::Serialise(b, 128, 1023));
			};

			std::vector<VpUnit::CodingEvidence::TileMeasure> mainWant, mainBatch;
			collectSequence(1u, &mainWant, &mainBatch);
			assertSequenceParity(mainWant, mainBatch, "main");

			// Concurrent multi-thread execution verifying thread_local scratch isolation across threads (zero Assert::* inside worker threads).
			std::vector<VpUnit::CodingEvidence::TileMeasure> wantA, threadBatchA, wantB, threadBatchB;
			{
				ThreadJoinGuard guardA, guardB;
				guardA.t = std::thread([&]() { collectSequence(11u, &wantA, &threadBatchA); });
				guardB.t = std::thread([&]() { collectSequence(29u, &wantB, &threadBatchB); });
			}
			Assert::AreEqual(mainBatch.size(), threadBatchA.size());
			Assert::AreEqual(mainBatch.size(), threadBatchB.size());
			assertSequenceParity(wantA, threadBatchA, "threadA");
			assertSequenceParity(wantB, threadBatchB, "threadB");

			std::vector<VpUnit::CodingEvidence::TileMeasure> refWantA, mainRefA, refWantB, mainRefB;
			collectSequence(11u, &refWantA, &mainRefA);
			collectSequence(29u, &refWantB, &mainRefB);
			assertBitExactBatch(mainRefA, threadBatchA, "mainRefA-vs-threadBatchA");
			assertBitExactBatch(mainRefB, threadBatchB, "mainRefB-vs-threadBatchB");
			Assert::IsTrue(VpUnit::CodingEvidence::Serialise(threadBatchA, 128, 1023) != VpUnit::CodingEvidence::Serialise(threadBatchB, 128, 1023),
				L"Negative control: distinct seed batches must produce distinct CodingEvidence measurements");

			// Serialise -> Deserialise byte-exact round-trip and malformed-buffer rejection.
			const std::vector<uint8_t> bytes = VpUnit::CodingEvidence::Serialise(mainBatch, 128, 1023);
			Assert::IsFalse(bytes.empty());

			std::vector<VpUnit::CodingEvidence::TileMeasure> decoded;
			Assert::IsTrue(VpUnit::CodingEvidence::Deserialise(bytes.data(), bytes.size(), decoded));
			Assert::AreEqual(mainBatch.size(), decoded.size());
			for (size_t i = 0; i < mainBatch.size(); ++i)
				Inp01Ref::AssertTileMeasureParity(mainBatch[i], decoded[i], "roundtrip#" + std::to_string(i));

			const std::vector<uint8_t> reserialised = VpUnit::CodingEvidence::Serialise(decoded, 128, 1023);
			Assert::IsTrue(bytes == reserialised, L"Serialise -> Deserialise -> Serialise must be byte-exact");

			// Malformed / truncated inputs must fail cleanly without partial records.
			std::vector<VpUnit::CodingEvidence::TileMeasure> badOut;
			Assert::IsFalse(VpUnit::CodingEvidence::Deserialise(nullptr, 0u, badOut));
			Assert::IsFalse(VpUnit::CodingEvidence::Deserialise(bytes.data(), bytes.size() - 1u, badOut));
			Assert::IsTrue(badOut.empty());
			std::vector<uint8_t> corrupted = bytes;
			corrupted[0] ^= 0xFFu;
			Assert::IsFalse(VpUnit::CodingEvidence::Deserialise(corrupted.data(), corrupted.size(), badOut));
		}
	};

	// =================================================================================================
	// Suite 2: MOT-01 — CameraModel::SolveMinimal & FitWeighted for Homography
	// =================================================================================================
	TEST_CLASS(P3CameraHomographyParityTests)
	{
	public:
		TEST_METHOD(MinimalAndWeightedHomographyBitExactParityAcrossSizesAndWeights)
		{
			CameraModel::SplitMix64 rng(0xC0FFEE123456789Bull);

			// 1. Minimal 4-point projective warps across 25 diverse synthetic cameras (including non-positive .w ignored by minimal).
			for (int trial = 0; trial < 25; ++trial)
			{
				CameraModel::Params truth;
				truth.type = CameraModel::ModelType::Homography;
				const double ang = (rng.Unit() - 0.5) * 0.12;
				const double zoom = 0.92 + 0.16 * rng.Unit();
				truth.h[0] = zoom * std::cos(ang) + (rng.Unit() - 0.5) * 0.03;
				truth.h[1] = -zoom * std::sin(ang) + (rng.Unit() - 0.5) * 0.03;
				truth.h[2] = (rng.Unit() - 0.5) * 45.0;
				truth.h[3] = zoom * std::sin(ang) + (rng.Unit() - 0.5) * 0.03;
				truth.h[4] = zoom * std::cos(ang) + (rng.Unit() - 0.5) * 0.03;
				truth.h[5] = (rng.Unit() - 0.5) * 30.0;
				truth.h[6] = (rng.Unit() - 0.5) * 2.5e-4;
				truth.h[7] = (rng.Unit() - 0.5) * 2.5e-4;
				truth.h[8] = 1.0;

				const double basePts[4][2] = {
					{ -820.0 + 90.0 * rng.Unit(), -460.0 + 70.0 * rng.Unit() },
					{  790.0 - 80.0 * rng.Unit(), -430.0 + 65.0 * rng.Unit() },
					{  840.0 - 75.0 * rng.Unit(),  470.0 - 60.0 * rng.Unit() },
					{ -770.0 + 85.0 * rng.Unit(),  450.0 - 70.0 * rng.Unit() }
				};

				CameraModel::Sample samples[4] = {};
				for (int i = 0; i < 4; ++i)
				{
					samples[i].x = basePts[i][0];
					samples[i].y = basePts[i][1];
					CameraModel::Displacement(truth, samples[i].x, samples[i].y, &samples[i].dx, &samples[i].dy);
					// Deliberately vary weights (including 0 and negative) to verify SolveMinimal treats all 4 points as w = 1.0.
					samples[i].w = (i == 1) ? 0.0 : ((i == 2) ? -3.0 : 2.5);
				}

				CameraModel::Params refOut, prodOut;
				Assert::IsTrue(Mot01Ref::RefSolveHomography(samples, 4, true, 0.0, refOut));
				Assert::IsTrue(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, samples, 4, prodOut));
				Assert::IsTrue(prodOut.type == CameraModel::ModelType::Homography);
				for (int k = 0; k < 9; ++k)
				{
					Assert::AreEqual(refOut.h[k], prodOut.h[k], 1e-12, W("minimal h[" + std::to_string(k) + "]").c_str());
					Assert::AreEqual(truth.h[k], prodOut.h[k], 1e-10, W("minimal vs truth h[" + std::to_string(k) + "]").c_str());
				}
			}

			// 2. Weighted DLT fits across N = 4, 12, 256, 2048 with mixed positive, zero, and negative weights + measurement noise.
			const int sampleCounts[4] = { 4, 12, 256, 2048 };
			const double halfDiag = 0.5 * std::hypot(3840.0, 2160.0);

			for (int n : sampleCounts)
			{
				for (int weightMode = 0; weightMode < 3; ++weightMode)
				{
					CameraModel::Params truth;
					truth.type = CameraModel::ModelType::Homography;
					truth.h[0] = 1.015;  truth.h[1] = -0.018; truth.h[2] = 14.25;
					truth.h[3] = 0.021;  truth.h[4] = 0.992;  truth.h[5] = -9.75;
					truth.h[6] = 1.4e-4; truth.h[7] = -1.1e-4; truth.h[8] = 1.0;

					std::vector<CameraModel::Sample> samples(static_cast<size_t>(n));
					for (int i = 0; i < n; ++i)
					{
						CameraModel::Sample& smp = samples[static_cast<size_t>(i)];
						if (n == 4)
						{
							smp.x = ((i == 1 || i == 2) ? 960.0 : -960.0) + (rng.Unit() - 0.5) * 40.0;
							smp.y = ((i >= 2) ? 540.0 : -540.0) + (rng.Unit() - 0.5) * 40.0;
						}
						else
						{
							smp.x = (rng.Unit() * 2.0 - 1.0) * 1800.0;
							smp.y = (rng.Unit() * 2.0 - 1.0) * 1000.0;
						}
						CameraModel::Displacement(truth, smp.x, smp.y, &smp.dx, &smp.dy);
						if (n > 4)
						{
							// Small realistic vector noise so residuals are non-zero across all normal-equation entries.
							smp.dx += (rng.Unit() - 0.5) * 0.35;
							smp.dy += (rng.Unit() - 0.5) * 0.35;
						}

						if (weightMode == 0 || n == 4)
							smp.w = 0.1 + 4.9 * rng.Unit();
						else if (weightMode == 1)
							smp.w = ((i % 3) == 0 && i >= 4) ? 0.0 : (0.2 + 3.5 * rng.Unit());
						else
							smp.w = ((i % 4) == 0 && i >= 4) ? 0.0 : (((i % 5) == 0 && i >= 4) ? -2.25 : (0.15 + 6.0 * rng.Unit()));
					}

					CameraModel::Params refOut, prodOut;
					Assert::IsTrue(Mot01Ref::RefSolveHomography(samples.data(), n, false, halfDiag, refOut));
					Assert::IsTrue(CameraModel::FitWeighted(CameraModel::ModelType::Homography, samples.data(), n, halfDiag, prodOut));
					Assert::IsTrue(prodOut.type == CameraModel::ModelType::Homography);
					for (int k = 0; k < 9; ++k)
					{
						Assert::AreEqual(refOut.h[k], prodOut.h[k], 1e-12,
							W("weighted N=" + std::to_string(n) + " mode=" + std::to_string(weightMode) + " h[" + std::to_string(k) + "]").c_str());
					}
				}
			}
		}

		TEST_METHOD(DegenerateInputsRejectedIdenticallyToReference)
		{
			const double scale = 0.5 * std::hypot(1920.0, 1080.0);
			const CameraModel::Sample goodQuad[4] = {
				{ -500.0, -300.0,  12.0, -5.0, 1.0 },
				{  500.0, -300.0,  16.0, -3.0, 1.0 },
				{  500.0,  300.0,  14.0,  4.0, 1.0 },
				{ -500.0,  300.0,  10.0,  2.0, 1.0 }
			};
			CameraModel::Params out;

			// 1. Null pointer and invalid counts (n < 4, and n != 4 for minimal).
			Assert::IsFalse(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, nullptr, 4, out));
			Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, nullptr, 4, scale, out));
			for (int badCount : { -1, 0, 1, 2, 3 })
			{
				Assert::IsFalse(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, goodQuad, badCount, out));
				Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, goodQuad, badCount, scale, out));
				Assert::IsFalse(Mot01Ref::RefSolveHomography(goodQuad, badCount, false, scale, out));
			}
			CameraModel::Sample fivePts[5] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3], { 0.0, 0.0, 13.0, -0.5, 1.0 } };
			Assert::IsFalse(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, fivePts, 5, out));

			// 2. Collinear 3-of-4 source points (all 4 triplets) and collinear 3-of-4 destination points.
			for (int replaceIdx = 0; replaceIdx < 4; ++replaceIdx)
			{
				const int a = (replaceIdx + 1) & 3;
				const int b = (replaceIdx + 2) & 3;
				CameraModel::Sample colSrc[4] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3] };
				colSrc[replaceIdx].x = 0.5 * (goodQuad[a].x + goodQuad[b].x);
				colSrc[replaceIdx].y = 0.5 * (goodQuad[a].y + goodQuad[b].y);
				Assert::IsFalse(Mot01Ref::RefSolveHomography(colSrc, 4, true, 0.0, out));
				Assert::IsFalse(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, colSrc, 4, out));

				CameraModel::Sample colDst[4] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3] };
				const double qaX = goodQuad[a].x + goodQuad[a].dx, qaY = goodQuad[a].y + goodQuad[a].dy;
				const double qbX = goodQuad[b].x + goodQuad[b].dx, qbY = goodQuad[b].y + goodQuad[b].dy;
				colDst[replaceIdx].dx = 0.5 * (qaX + qbX) - colDst[replaceIdx].x;
				colDst[replaceIdx].dy = 0.5 * (qaY + qbY) - colDst[replaceIdx].y;
				Assert::IsFalse(Mot01Ref::RefSolveHomography(colDst, 4, true, 0.0, out));
				Assert::IsFalse(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, colDst, 4, out));
			}

			// 3. NaN / Inf coordinate or weight (including NaN coordinate on a w == 0 sample!).
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();
			const double nonFiniteVals[3] = { nan, inf, -inf };
			for (double bad : nonFiniteVals)
			{
				for (int field = 0; field < 4; ++field)
				{
					CameraModel::Sample badMin[4] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3] };
					if (field == 0) badMin[2].x = bad;
					else if (field == 1) badMin[2].y = bad;
					else if (field == 2) badMin[2].dx = bad;
					else badMin[2].dy = bad;
					Assert::IsFalse(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, badMin, 4, out));

					// Extra 5th sample with w == 0.0 carrying NaN/Inf coordinate: must still be rejected by IsFiniteBits!
					CameraModel::Sample badWeighted[5] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3], { 10.0, 20.0, 1.0, 2.0, 0.0 } };
					if (field == 0) badWeighted[4].x = bad;
					else if (field == 1) badWeighted[4].y = bad;
					else if (field == 2) badWeighted[4].dx = bad;
					else badWeighted[4].dy = bad;
					Assert::IsFalse(Mot01Ref::RefSolveHomography(badWeighted, 5, false, scale, out));
					Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, badWeighted, 5, scale, out));
				}
			}

			// Infinite weight and all-NaN weights must return false.
			{
				CameraModel::Sample infW[4] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3] };
				infW[1].w = inf;
				Assert::IsFalse(Mot01Ref::RefSolveHomography(infW, 4, false, scale, out));
				Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, infW, 4, scale, out));

				CameraModel::Sample allNanW[4] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3] };
				for (int i = 0; i < 4; ++i)
					allNanW[i].w = nan;
				Assert::IsFalse(Mot01Ref::RefSolveHomography(allNanW, 4, false, scale, out));
				Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, allNanW, 4, scale, out));
			}

			// 4. Zero / negative total weight.
			{
				CameraModel::Sample zeroW[4] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3] };
				zeroW[0].w = 0.0; zeroW[1].w = -1.0; zeroW[2].w = 0.0; zeroW[3].w = -5.0;
				Assert::IsFalse(Mot01Ref::RefSolveHomography(zeroW, 4, false, scale, out));
				Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, zeroW, 4, scale, out));
			}

			// 5. Tiny source spread (ms <= spreadTol).
			{
				CameraModel::Sample tinySpread[4] = {
					{ 100.0,        -50.0,        2.0, 3.0, 1.0 },
					{ 100.0 + 1e-8, -50.0,        2.0, 3.0, 1.0 },
					{ 100.0,        -50.0 + 1e-8, 2.0, 3.0, 1.0 },
					{ 100.0 + 1e-8, -50.0 + 1e-8, 2.0, 3.0, 1.0 }
				};
				Assert::IsFalse(Mot01Ref::RefSolveHomography(tinySpread, 4, false, scale, out));
				Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, tinySpread, 4, scale, out));
			}

			// 6. Singular destination: (a) collapsed to a single point (md == 0), and (b) collapsed onto a 1D line (md > spreadTol, 8x8 rank deficient).
			{
				CameraModel::Sample collapsedPt[4] = { goodQuad[0], goodQuad[1], goodQuad[2], goodQuad[3] };
				for (int i = 0; i < 4; ++i)
				{
					collapsedPt[i].dx = -collapsedPt[i].x;
					collapsedPt[i].dy = -collapsedPt[i].y;
				}
				Assert::IsFalse(Mot01Ref::RefSolveHomography(collapsedPt, 4, false, scale, out));
				Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, collapsedPt, 4, scale, out));
				Assert::IsFalse(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, collapsedPt, 4, out));

				// (b) Collinear source points on a 1D line (ms > spreadTol, md > spreadTol, 8x8 normal matrix rank-deficient).
				CameraModel::Sample collapsedLine[6] = {
					{ -500.0, -250.0,  10.0,  20.0, 1.0 },
					{ -300.0, -150.0,  12.0, -15.0, 1.0 },
					{ -100.0,  -50.0,  -8.0,  35.0, 1.0 },
					{  100.0,   50.0,  14.0, -25.0, 1.0 },
					{  300.0,  150.0, -16.0,  40.0, 1.0 },
					{  500.0,  250.0,  18.0, -10.0, 1.0 }
				};
				Assert::IsFalse(Mot01Ref::RefSolveHomography(collapsedLine, 6, false, scale, out));
				Assert::IsFalse(CameraModel::FitWeighted(CameraModel::ModelType::Homography, collapsedLine, 6, scale, out));
			}
		}

		TEST_METHOD(ProjectiveWarpCornerAccuracyBeatsAffineAndUnnormalizedDltNegativeControls)
		{
			// Mandatory In-Test Negative Control (Rule 3):
			// On a real perspective camera warp, both an Affine-only (dropped-perspective) fit and an
			// unnormalized raw-pixel normal-equations DLT fail projective corner accuracy, whereas
			// Hartley-normalized SolveMinimal / FitWeighted(Homography) hit < 1e-9 px corner accuracy!
			const CameraModel::Rect pic{ 0, 0, 1920, 1080 };
			const double diag = std::hypot(1920.0, 1080.0);
			const double halfDiag = 0.5 * diag;

			CameraModel::Params truth;
			truth.type = CameraModel::ModelType::Homography;
			truth.h[0] = 1.02;    truth.h[1] = -0.015;  truth.h[2] = 18.0;
			truth.h[3] = 0.012;   truth.h[4] = 0.985;   truth.h[5] = -11.0;
			truth.h[6] = 1.8e-4;  truth.h[7] = -1.2e-4; truth.h[8] = 1.0;

			std::vector<CameraModel::Sample> samples;
			for (int gy = 0; gy < 6; ++gy)
			{
				for (int gx = 0; gx < 8; ++gx)
				{
					CameraModel::Sample smp;
					smp.x = -840.0 + gx * 240.0;
					smp.y = -450.0 + gy * 180.0;
					CameraModel::Displacement(truth, smp.x, smp.y, &smp.dx, &smp.dy);
					smp.w = 1.0 + 0.25 * ((gx + gy) % 4);
					samples.push_back(smp);
				}
			}

			// 1. Negative Control A: Affine-only fit drops perspective (h[6]=h[7]=0) -> > 20 px corner error.
			CameraModel::Params affineFit;
			Assert::IsTrue(CameraModel::FitWeighted(CameraModel::ModelType::Affine, samples.data(),
				static_cast<int>(samples.size()), halfDiag, affineFit));
			const double affineCornerErrPx = CameraModel::MaxCornerDifference(truth, affineFit, pic) * diag;
			Assert::IsTrue(affineCornerErrPx > 20.0,
				W("Negative control A failed: affine fit corner error was only " + std::to_string(affineCornerErrPx)).c_str());

			// 2. Negative Control B: Unnormalized raw-pixel normal-equations DLT fails pivot conditioning on uncentered
			// high-offset coordinates (shifted by (1e5, 1e5): min pivot ratio ~3.6e-21 << 1e-11), whereas Hartley-normalized
			// FitWeighted & SolveMinimal recover the exact same shifted projective warp to < 1e-9 px corner error!
			{
				const double offX = 1.0e5, offY = 1.0e5;
				const double tFwd[9] = { 1.0, 0.0, offX, 0.0, 1.0, offY, 0.0, 0.0, 1.0 };
				const double tInv[9] = { 1.0, 0.0, -offX, 0.0, 1.0, -offY, 0.0, 0.0, 1.0 };
				double tmp[9] = {}, hs[9] = {};
				Mot01Ref::RefMul3x3(truth.h, tInv, tmp);
				Mot01Ref::RefMul3x3(tFwd, tmp, hs);
				CameraModel::Params shiftedTruth;
				shiftedTruth.type = CameraModel::ModelType::Homography;
				for (int i = 0; i < 9; ++i)
					shiftedTruth.h[i] = hs[i] / hs[8];

				std::vector<CameraModel::Sample> shiftedSamples;
				for (int gy = 0; gy < 6; ++gy)
				{
					for (int gx = 0; gx < 8; ++gx)
					{
						CameraModel::Sample smp;
						smp.x = offX - 840.0 + gx * 240.0;
						smp.y = offY - 450.0 + gy * 180.0;
						CameraModel::Displacement(shiftedTruth, smp.x, smp.y, &smp.dx, &smp.dy);
						smp.w = 1.0 + 0.25 * ((gx + gy) % 4);
						shiftedSamples.push_back(smp);
					}
				}

				auto maxShiftedCornerErrPx = [&](const CameraModel::Params& cand) -> double {
					const double checkPts[5][2] = {
						{ offX - 960.0, offY - 540.0 },
						{ offX + 960.0, offY - 540.0 },
						{ offX + 960.0, offY + 540.0 },
						{ offX - 960.0, offY + 540.0 },
						{ offX,         offY         }
					};
					double worst = 0.0;
					for (int i = 0; i < 5; ++i)
					{
						double ax = 0.0, ay = 0.0, bx = 0.0, by = 0.0;
						CameraModel::Displacement(shiftedTruth, checkPts[i][0], checkPts[i][1], &ax, &ay);
						CameraModel::Displacement(cand, checkPts[i][0], checkPts[i][1], &bx, &by);
						worst = (std::max)(worst, std::hypot(ax - bx, ay - by));
					}
					return worst;
				};

				CameraModel::Params unnormFit;
				const bool unnormOk = Mot01Ref::NaiveUnnormalizedWeightedDlt(
					shiftedSamples.data(), static_cast<int>(shiftedSamples.size()), unnormFit);
				const double unnormErrPx = unnormOk ? maxShiftedCornerErrPx(unnormFit) : 1e9;
				Assert::IsTrue(!unnormOk || unnormErrPx > 1e-3,
					L"Negative control B failed: unnormalized normal-equations DLT must fail conditioning on high-offset coordinates");

				CameraModel::Params shiftedHomFit;
				Assert::IsTrue(CameraModel::FitWeighted(CameraModel::ModelType::Homography,
					shiftedSamples.data(), static_cast<int>(shiftedSamples.size()), halfDiag, shiftedHomFit));
				Assert::IsTrue(maxShiftedCornerErrPx(shiftedHomFit) < 1e-9,
					L"Hartley-normalized FitWeighted must achieve < 1e-9 px on high-offset coordinates");

				const CameraModel::Sample shiftedQuad[4] = {
					shiftedSamples[0], shiftedSamples[7], shiftedSamples[47], shiftedSamples[40]
				};
				CameraModel::Params shiftedMinFit;
				Assert::IsTrue(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, shiftedQuad, 4, shiftedMinFit));
				Assert::IsTrue(maxShiftedCornerErrPx(shiftedMinFit) < 1e-9,
					L"Hartley-normalized SolveMinimal must achieve < 1e-9 px on high-offset coordinates");
			}

			// 3. Production FitWeighted(Homography) & SolveMinimal(Homography) hit < 1e-9 px corner error!
			CameraModel::Params homFit;
			Assert::IsTrue(CameraModel::FitWeighted(CameraModel::ModelType::Homography, samples.data(),
				static_cast<int>(samples.size()), halfDiag, homFit));
			const double homCornerErrPx = CameraModel::MaxCornerDifference(truth, homFit, pic) * diag;
			Assert::IsTrue(homCornerErrPx < 1e-9,
				W("Homography FitWeighted corner error exceeded 1e-9 px: " + std::to_string(homCornerErrPx)).c_str());

			const CameraModel::Sample cornerQuad[4] = {
				samples[0], samples[7], samples[47], samples[40]
			};
			CameraModel::Params minFit;
			Assert::IsTrue(CameraModel::SolveMinimal(CameraModel::ModelType::Homography, cornerQuad, 4, minFit));
			const double minCornerErrPx = CameraModel::MaxCornerDifference(truth, minFit, pic) * diag;
			Assert::IsTrue(minCornerErrPx < 1e-9,
				W("Homography SolveMinimal corner error exceeded 1e-9 px: " + std::to_string(minCornerErrPx)).c_str());
		}
	};

	// =================================================================================================
	// Suite 3: COL-06 — Cam16LutCache::KeyFromParameters + AppearanceStage::ShaderParameters
	// =================================================================================================
	TEST_CLASS(P3Cam16LutKeyParityTests)
	{
	public:
		static AppearanceStage::Decision MakeActiveAppearanceDecision()
		{
			AppearanceStage::Inputs in;
			in.on = true;
			in.strength = 0.85;
			in.room.room = RoomLight::Room::Auto;
			in.record.smoothedLux = 38.0;
			in.record.valid = true;
			in.recordAvailable = true;
			in.screenWhiteNits = 64.0;
			in.screenWhiteMeasured = true;
			in.trimApplied = true;
			in.trimTargetNits = 175.0;
			in.trimSaturationGain = 1.14;
			in.sdrTargetNits = 120.0;
			in.sourceSdr = false;
			in.toeKnee = 0.075;
			in.signalPq = false;
			in.outputGamma = 2.2;
			in.transferSupported = true;
			in.transferKind = 1;
			in.transferParam = 0.015;
			RoomLight::Smoother smoother;
			return AppearanceStage::Decide(in, smoother);
		}

		TEST_METHOD(FastPathOrderedKeyMatchesPermutationsAndDetectsOneUlpOnAllFortyEightParams)
		{
			const AppearanceStage::Decision dec = MakeActiveAppearanceDecision();
			Assert::IsTrue(dec.active);
			const AppearanceStage::ParameterList& params = dec.parameters;
			Assert::AreEqual(size_t(AppearanceStage::LutCacheKey::kParamCount), params.size());

			// Explicitly verify the 4 post-LUT analytic parameter slots (20, 21, 22, 28) stay present in order.
			Assert::AreEqual(std::string("apx_strength"), std::string(params[20].first));
			Assert::AreEqual(std::string("apx_veil"), std::string(params[21].first));
			Assert::AreEqual(std::string("apx_screen_nits"), std::string(params[22].first));
			Assert::AreEqual(std::string("apx_knee"), std::string(params[28].first));

			const Cam16LutCache::Key baseKey = Cam16LutCache::KeyFromParameters(params, 42u);
			Assert::IsTrue(baseKey.valid);
			Assert::AreEqual(uint64_t(42u), baseKey.deviceEpoch);
			Assert::IsFalse(Cam16LutCache::KeyEqual(baseKey, Cam16LutCache::KeyFromParameters(params, 43u)),
				L"deviceEpoch mismatch must invalidate key");

			// Ordered list with distinct heap-allocated const char* pointers (forces strcmp rather than pointer-identity).
			std::vector<std::string> ownedNames;
			ownedNames.reserve(params.size());
			AppearanceStage::ParameterList clonedPtrParams;
			clonedPtrParams.reserve(params.size());
			for (size_t i = 0; i < params.size(); ++i)
			{
				ownedNames.push_back(std::string(params[i].first));
				Assert::IsTrue(ownedNames.back().c_str() != params[i].first);
				clonedPtrParams.push_back({ ownedNames.back().c_str(), params[i].second });
			}
			const Cam16LutCache::Key clonedPtrKey = Cam16LutCache::KeyFromParameters(clonedPtrParams, 42u);
			Assert::IsTrue(clonedPtrKey.valid);
			Assert::IsTrue(Cam16LutCache::KeyEqual(baseKey, clonedPtrKey));

			// Reversed permutation and 5 deterministic Fisher-Yates shuffles must produce identical Key.
			AppearanceStage::ParameterList reversed(params.rbegin(), params.rend());
			const Cam16LutCache::Key revKey = Cam16LutCache::KeyFromParameters(reversed, 42u);
			Assert::IsTrue(revKey.valid);
			Assert::IsTrue(Cam16LutCache::KeyEqual(baseKey, revKey));

			CameraModel::SplitMix64 rng(0x5EED48CAFEull);
			for (int p = 0; p < 5; ++p)
			{
				AppearanceStage::ParameterList shuffled = clonedPtrParams;
				for (size_t i = shuffled.size() - 1u; i > 0u; --i)
				{
					const size_t j = static_cast<size_t>(rng.Below(static_cast<uint32_t>(i + 1u)));
					std::swap(shuffled[i], shuffled[j]);
				}
				const Cam16LutCache::Key shufKey = Cam16LutCache::KeyFromParameters(shuffled, 42u);
				Assert::IsTrue(shufKey.valid);
				Assert::IsTrue(Cam16LutCache::KeyEqual(baseKey, shufKey),
					W("Shuffled permutation #" + std::to_string(p) + " disagreed with fast-path ordered key").c_str());
			}

			// 1-ULP sensitivity on EVERY SINGLE ONE of the 44 baked parameters; P6-CAM16: 20, 21, 22, 28 explicitly insensitive.
			for (size_t idx = 0; idx < AppearanceStage::LutCacheKey::kParamCount; ++idx)
			{
				AppearanceStage::ParameterList mutated = params;
				const float origFloat = static_cast<float>(mutated[idx].second);
				uint32_t rawBits = 0u;
				std::memcpy(&rawBits, &origFloat, sizeof(rawBits));
				rawBits ^= 1u;   // flip lowest mantissa bit (1 ULP)
				float ulpFloat = 0.0f;
				std::memcpy(&ulpFloat, &rawBits, sizeof(ulpFloat));
				mutated[idx].second = static_cast<double>(ulpFloat);

				const Cam16LutCache::Key mutOrderedKey = Cam16LutCache::KeyFromParameters(mutated, 42u);
				Assert::IsTrue(mutOrderedKey.valid);
				// P6-CAM16: the 4 per-pixel slots (20, 21, 22, 28) are not baked, so their flip must leave the key unchanged.
				const bool perPixelSlot = idx == 20 || idx == 21 || idx == 22 || idx == 28;
				if (perPixelSlot)
					Assert::IsTrue(Cam16LutCache::KeyEqual(baseKey, mutOrderedKey),
						W("1-ULP flip of per-pixel slot " + std::to_string(idx) + " (" + params[idx].first + ") changed the key").c_str());
				else
					Assert::IsFalse(Cam16LutCache::KeyEqual(baseKey, mutOrderedKey),
						W("1-ULP flip went undetected at index " + std::to_string(idx) + " (" + params[idx].first + ")").c_str());

				// Also verify 1-ULP sensitivity through the out-of-order fallback path!
				std::reverse(mutated.begin(), mutated.end());
				const Cam16LutCache::Key mutRevKey = Cam16LutCache::KeyFromParameters(mutated, 42u);
				Assert::IsTrue(mutRevKey.valid);
				Assert::IsTrue(Cam16LutCache::KeyEqual(mutOrderedKey, mutRevKey));
			}

			// IEEE-754 +0.0 vs -0.0 bit-pattern preservation on both fast path and fallback path.
			// P6-CAM16: on a baked slot (27 apx_trc_param); slot 28 (apx_knee) is per-pixel and no longer keyed.
			{
				AppearanceStage::ParameterList posZero = params;
				AppearanceStage::ParameterList negZero = params;
				posZero[27].second = 0.0;
				negZero[27].second = -0.0;
				const Cam16LutCache::Key kPos = Cam16LutCache::KeyFromParameters(posZero, 1u);
				const Cam16LutCache::Key kNeg = Cam16LutCache::KeyFromParameters(negZero, 1u);
				Assert::IsFalse(Cam16LutCache::KeyEqual(kPos, kNeg), L"-0.0f and +0.0f have distinct float bit patterns");
				std::reverse(negZero.begin(), negZero.end());
				Assert::IsTrue(Cam16LutCache::KeyEqual(kNeg, Cam16LutCache::KeyFromParameters(negZero, 1u)));
			}
		}

		TEST_METHOD(KeyFromParametersAdversarialMalformedDuplicateAndOutOfOrderInputs)
		{
			const AppearanceStage::Decision dec = MakeActiveAppearanceDecision();
			AppearanceStage::ParameterList distinctParams = dec.parameters;
			// Assign strictly distinct values to all 48 parameters so any slot mix-up or partial fast-path write is exposed.
			for (size_t i = 0; i < distinctParams.size(); ++i)
				distinctParams[i].second = 0.125 + static_cast<double>(i) * 0.375;

			const Cam16LutCache::Key expectedKey = Cam16LutCache::KeyFromParameters(distinctParams, 9u);
			Assert::IsTrue(expectedKey.valid);

			// 1. Missing 1 parameter (47 params -> valid == false).
			for (size_t dropIdx : { size_t(0), size_t(20), size_t(28), size_t(47) })
			{
				AppearanceStage::ParameterList missing = distinctParams;
				missing.erase(missing.begin() + static_cast<std::ptrdiff_t>(dropIdx));
				Assert::AreEqual(size_t(47), missing.size());
				const Cam16LutCache::Key k = Cam16LutCache::KeyFromParameters(missing, 9u);
				Assert::IsFalse(k.valid, W("47-param list dropping index " + std::to_string(dropIdx) + " must be invalid").c_str());
			}

			// 2. Null entry.first pointer: skipped safely without crash.
			{
				AppearanceStage::ParameterList nullReplacing48 = distinctParams;
				nullReplacing48[21].first = nullptr;
				Assert::IsFalse(Cam16LutCache::KeyFromParameters(nullReplacing48, 9u).valid);

				AppearanceStage::ParameterList nullExtra49;
				nullExtra49.push_back({ nullptr, 999.0 });
				nullExtra49.insert(nullExtra49.end(), distinctParams.begin(), distinctParams.end());
				const Cam16LutCache::Key kNullSkipped = Cam16LutCache::KeyFromParameters(nullExtra49, 9u);
				Assert::IsTrue(kNullSkipped.valid);
				Assert::IsTrue(Cam16LutCache::KeyEqual(expectedKey, kNullSkipped));
			}

			// 3. Duplicate parameter name: first occurrence wins (exact parity with original O(N^2) loop).
			{
				AppearanceStage::ParameterList withLeadingDup;
				const double firstOverride = 777.25;
				withLeadingDup.push_back({ "apx_strength", firstOverride });
				withLeadingDup.insert(withLeadingDup.end(), distinctParams.begin(), distinctParams.end());
				const Cam16LutCache::Key kDup = Cam16LutCache::KeyFromParameters(withLeadingDup, 9u);
				Assert::IsTrue(kDup.valid);

				AppearanceStage::ParameterList manualFirstWins = distinctParams;
				manualFirstWins[20].second = firstOverride;
				Assert::IsTrue(Cam16LutCache::KeyEqual(Cam16LutCache::KeyFromParameters(manualFirstWins, 9u), kDup),
					L"Duplicate parameter name must keep the first occurrence");

				// Size == 48 trap: replacing index 47 ("apx_hunt_scale") with duplicate "apr_dc_r" must yield valid == false!
				AppearanceStage::ParameterList dup48MissingLast = distinctParams;
				dup48MissingLast[47] = { "apr_dc_r", 99.0 };
				Assert::IsFalse(Cam16LutCache::KeyFromParameters(dup48MissingLast, 9u).valid);
			}

			// 4. Extra unknown 49th parameter (both appended and prepended) -> valid == true with identical key.
			{
				AppearanceStage::ParameterList extraTail = distinctParams;
				extraTail.push_back({ "apx_future_unused_param", 42.0 });
				const Cam16LutCache::Key kTail = Cam16LutCache::KeyFromParameters(extraTail, 9u);
				Assert::IsTrue(kTail.valid);
				Assert::IsTrue(Cam16LutCache::KeyEqual(expectedKey, kTail));

				AppearanceStage::ParameterList extraHead;
				extraHead.push_back({ "apx_future_unused_param", 42.0 });
				extraHead.insert(extraHead.end(), distinctParams.begin(), distinctParams.end());
				const Cam16LutCache::Key kHead = Cam16LutCache::KeyFromParameters(extraHead, 9u);
				Assert::IsTrue(kHead.valid);
				Assert::IsTrue(Cam16LutCache::KeyEqual(expectedKey, kHead));
			}

			// 5. Swapped two adjacent names at size == 48 -> triggers fallback mid-scan cleanly and produces identical key.
			for (size_t swapIdx : { size_t(0), size_t(20), size_t(46) })
			{
				AppearanceStage::ParameterList swapped = distinctParams;
				std::swap(swapped[swapIdx], swapped[swapIdx + 1u]);
				Assert::AreEqual(size_t(48), swapped.size());
				const Cam16LutCache::Key kSwapped = Cam16LutCache::KeyFromParameters(swapped, 9u);
				Assert::IsTrue(kSwapped.valid);
				Assert::IsTrue(Cam16LutCache::KeyEqual(expectedKey, kSwapped),
					W("Adjacent swap at index " + std::to_string(swapIdx) + " corrupted key").c_str());
			}
		}
	};

	// =================================================================================================
	// Suite 4: COL-07 / COL-09 — ExtendedRange::CarryOnePassBody & ExtendedRangeStage
	// =================================================================================================
	TEST_CLASS(P3ExtendedRangeCpuParityTests)
	{
	public:
		static pl_color_space MakeColorSpace(enum pl_color_primaries prim, enum pl_color_transfer trc)
		{
			pl_color_space cs{};
			cs.primaries = prim;
			cs.transfer = trc;
			return cs;
		}

		TEST_METHOD(CarryOnePassBodyContainsConversionClampAndImageStoreWithoutRemainderIfdef)
		{
			const char* const rawTwoPass = ExtendedRange::CarryBody();
			Assert::IsNotNull(rawTwoPass);
			const std::string twoPassBody(rawTwoPass);

			// Negative control: the original two-pass CARRY_BODY DOES contain #ifdef ER_REMAINDER.
			const size_t ifdefPos = twoPassBody.find("#ifdef ER_REMAINDER");
			Assert::IsTrue(ifdefPos != std::string::npos, L"CarryBody() must contain #ifdef ER_REMAINDER");

			const std::string body1 = ExtendedRange::CarryOnePassBody();
			const std::string body2 = ExtendedRange::CarryOnePassBody();
			Assert::IsFalse(body1.empty());
			Assert::AreEqual(body1, body2, L"CarryOnePassBody() must return identical text across repeated calls");

			// Exact prefix before #ifdef ER_REMAINDER (conversion + clamp) must be preserved byte-for-byte.
			Assert::AreEqual(twoPassBody.substr(0u, ifdefPos), body1.substr(0u, ifdefPos));

			// Must contain conversion + clamp + imageStore(er_remainder_out + final clipped color assignment.
			Assert::IsTrue(body1.find("er_convert_gamma") != std::string::npos);
			Assert::IsTrue(body1.find("er_convert_primaries") != std::string::npos);
			Assert::IsTrue(body1.find("vec3 er_clipped = clamp(color.rgb, 0.0, 1.0);") != std::string::npos);
			Assert::IsTrue(body1.find("imageStore(er_remainder_out") != std::string::npos);
			Assert::IsTrue(body1.find("color.rgb = er_clipped;") != std::string::npos);

			// Must exclude two-pass preprocessor conditionals completely.
			Assert::IsTrue(body1.find("#ifdef ER_REMAINDER") == std::string::npos);
			Assert::IsTrue(body1.find("#else") == std::string::npos);
			Assert::IsTrue(body1.find("#endif") == std::string::npos);
		}

		TEST_METHOD(ExtendedRangeStageStatusTransitionsHookFailureAndReleaseReset)
		{
			ExtendedRangeStage::Stage stage;
			Assert::AreEqual(std::string(""), stage.StatusShown(nullptr));
			Assert::IsFalse(stage.HookFailed());
			Assert::IsFalse(stage.Fallback(true).engaged);

			const pl_color_space dstBt709G24 = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			const pl_color_space dstBt2020Pq = MakeColorSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ);

			// 1. preserve = false (Original pathway): empty status, no hooks, no relabel.
			{
				ExtendedRangeStage::Frame f;
				f.preserve = false;
				f.moreCases = true;
				f.slotRuns = true;
				pl_color_space src = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks;
				Assert::IsFalse(stage.Prepare(f, src, dstBt709G24, hooks));
				Assert::IsTrue(hooks.empty());
				Assert::AreEqual(std::string(""), stage.StatusShown(nullptr));
			}

			// 2. preserve = true, slotRuns = false: visible off reason, NOT a downgrade fallback.
			{
				ExtendedRangeStage::Frame f;
				f.preserve = true;
				f.moreCases = true;
				f.slotRuns = false;
				pl_color_space src = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks;
				Assert::IsFalse(stage.Prepare(f, src, dstBt709G24, hooks));
				Assert::IsTrue(hooks.empty());
				Assert::AreEqual(
					std::string("off (colour.extended_range switched off in pipeline_slots_off)"),
					stage.StatusShown(nullptr));
				Assert::IsFalse(stage.Fallback(true).engaged);
			}

			// 3. preserve = true, slotRuns = true, active SDR: visible "kept (...)" across repeated steady-state frames.
			for (int rep = 0; rep < 5; ++rep)
			{
				ExtendedRangeStage::Frame f;
				f.preserve = true;
				f.moreCases = true;
				f.slotRuns = true;
				pl_color_space src = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks;
				Assert::IsTrue(stage.Prepare(f, src, dstBt709G24, hooks));
				Assert::IsFalse(hooks.empty());
				Assert::AreEqual(std::string("kept (cost not measured yet)"), stage.StatusShown(nullptr));
				Assert::IsFalse(stage.Fallback(true).engaged);
			}

			// 4. Design exclusion (SDR source on HDR PQ output): status immediately updates to "not needed: ...".
			{
				ExtendedRangeStage::Frame f;
				f.preserve = true;
				f.moreCases = true;
				f.slotRuns = true;
				pl_color_space src = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks;
				Assert::IsFalse(stage.Prepare(f, src, dstBt2020Pq, hooks));
				const std::string status = stage.StatusShown(nullptr);
				Assert::IsTrue(status.find("not needed: ") == 0u, W("Expected 'not needed: ...', got: " + status).c_str());
				Assert::IsFalse(stage.Fallback(true).engaged);
			}

			// 5. Active with temporalMixing = true -> visible MixClipsBtb fallback in both Fallback() and StatusShown().
			{
				ExtendedRangeStage::Frame f;
				f.preserve = true;
				f.moreCases = true;
				f.slotRuns = true;
				f.temporalActive = true;
				f.temporalMixing = true;
				pl_color_space src = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks;
				Assert::IsTrue(stage.Prepare(f, src, dstBt709G24, hooks));
				Assert::IsTrue(stage.MixClipsBtb());
				const FallbackCatalog::Decision fb = stage.Fallback(true);
				Assert::IsTrue(fb.engaged);
				Assert::AreEqual(fb.reason, stage.StatusShown(nullptr));
			}

			// 6. Back to clean active ("kept (...)"), then Release() MUST clear status AND invalidate cached status
			// so the very next identical active frame republishes "kept (cost not measured yet)"!
			{
				ExtendedRangeStage::Frame f;
				f.preserve = true;
				f.moreCases = true;
				f.slotRuns = true;
				pl_color_space src1 = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks1;
				Assert::IsTrue(stage.Prepare(f, src1, dstBt709G24, hooks1));
				Assert::AreEqual(std::string("kept (cost not measured yet)"), stage.StatusShown(nullptr));

				stage.Release();
				Assert::AreEqual(std::string(""), stage.StatusShown(nullptr), L"Release() must clear shown status");

				pl_color_space src2 = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks2;
				Assert::IsTrue(stage.Prepare(f, src2, dstBt709G24, hooks2));
				Assert::AreEqual(std::string("kept (cost not measured yet)"), stage.StatusShown(nullptr),
					L"Next frame after Release() must republish status even when inputs match pre-Release frame");
			}

			// 7. NoteDisabledHooks: ignores unrelated signatures, latches HookFailed on owned signature, surfaces visible fallback (Rule 4).
			{
				const uint64_t unrelatedSig = 0x1122334455667788ull;
				stage.NoteDisabledHooks(&unrelatedSig, 1);
				Assert::IsFalse(stage.HookFailed());

				const uint64_t carrySig = stage.CarryHooks().Carry()->signature;
				stage.NoteDisabledHooks(&carrySig, 1);
				Assert::IsTrue(stage.HookFailed());

				ExtendedRangeStage::Frame f;
				f.preserve = true;
				f.moreCases = true;
				f.slotRuns = true;
				pl_color_space src = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks;
				Assert::IsFalse(stage.Prepare(f, src, dstBt709G24, hooks));
				Assert::IsTrue(hooks.empty());
				Assert::IsTrue(stage.LastDecision().reason == ExtendedRange::Reason::HookFailed);

				const FallbackCatalog::Decision fb = stage.Fallback(true);
				Assert::IsTrue(fb.engaged, L"Disabled carry hook must engage visible fallback (Rule 4)");
				Assert::AreEqual(std::string("BTB/WTW"), fb.id);
				Assert::AreEqual(std::string("clipped: the carry hook was disabled by libplacebo"), fb.reason);
				Assert::AreEqual(fb.reason, stage.StatusShown(nullptr));

				// Transitioning preserve = false clears visible status on Original pathway while keeping HookFailed latched.
				f.preserve = false;
				Assert::IsFalse(stage.Prepare(f, src, dstBt709G24, hooks));
				Assert::AreEqual(std::string(""), stage.StatusShown(nullptr));
				Assert::IsTrue(stage.HookFailed());
			}
		}

		// SW-COLOUR SCO-C-5 (+ S05 N10; Gemini G9e: defect). Contract (sw-colour-spec.md): Stage::Release() clears
		// `hookFailed`. Before the fix one libplacebo hook disable switched BTB/WTW preservation off for the life of the
		// process: Release() (GPU teardown, a device rebuild) kept the latch, so the rebuilt hooks never ran again.
		// Fails at e25669215: HookFailed() is still true after Release() and the rebuilt frame decides HookFailed (no hooks).
		// Negative control (same stage, same inputs): WITHOUT Release() the latch must hold (a plain next frame is not a
		// rebuild), and after the reset a second disable latches again (the reset did not disable the detector).
		TEST_METHOD(ExtendedRangeStageReleaseClearsHookFailedAndTheRebuiltHookRunsAgain)
		{
			ExtendedRangeStage::Stage stage;
			const pl_color_space dst = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24);
			ExtendedRangeStage::Frame f;
			f.preserve = true;
			f.moreCases = true;
			f.slotRuns = true;
			auto prepare = [&stage, &f, &dst](std::vector<const pl_hook*>& hooks)
			{
				pl_color_space src = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				hooks.clear();
				return stage.Prepare(f, src, dst, hooks);
			};
			auto carryPlaced = [&stage](const std::vector<const pl_hook*>& hooks)
			{
				return std::find(hooks.begin(), hooks.end(), stage.CarryHooks().Carry()) != hooks.end();
			};

			// Precondition: an active SDR gamma 2.2 -> 2.4 frame places the carry hook.
			std::vector<const pl_hook*> hooks;
			Assert::IsTrue(prepare(hooks), L"precondition: the SDR frame is carried");
			Assert::IsTrue(carryPlaced(hooks), L"precondition: the carry hook is placed");

			// libplacebo disables the carry hook: latched, visible.
			const uint64_t carrySig = stage.CarryHooks().Carry()->signature;
			stage.NoteDisabledHooks(&carrySig, 1);
			Assert::IsTrue(stage.HookFailed());

			// Negative control: no Release() -> the next frame stays off (the latch is not cleared by a frame).
			Assert::IsFalse(prepare(hooks));
			Assert::IsTrue(hooks.empty(), L"latched: no hooks without a rebuild");
			Assert::IsTrue(stage.LastDecision().reason == ExtendedRange::Reason::HookFailed);
			Assert::IsTrue(stage.Fallback(true).engaged, L"latched: the visible BTB/WTW entry is engaged");
			Assert::IsTrue(stage.HookFailed());

			// The device is released (GPU teardown); the next frame rebuilds the hooks.
			stage.Release();
			Assert::IsFalse(stage.HookFailed(), L"SCO-C-5: Release() clears the hook-failure latch");
			Assert::IsTrue(prepare(hooks), L"SCO-C-5: the rebuilt frame is carried again");
			Assert::IsTrue(carryPlaced(hooks), L"SCO-C-5: the rebuilt carry hook is placed again");
			Assert::IsTrue(stage.LastDecision().Active());
			Assert::IsFalse(stage.Fallback(true).engaged, L"SCO-C-5: the BTB/WTW entry is released after the rebuild");
			Assert::AreEqual(std::string("kept (cost not measured yet)"), stage.StatusShown(nullptr));

			// The detector still works after the reset: a second disable latches again.
			const uint64_t rebuiltSig = stage.CarryHooks().Carry()->signature;
			stage.NoteDisabledHooks(&rebuiltSig, 1);
			Assert::IsTrue(stage.HookFailed(), L"a second disable after the rebuild latches again");
			Assert::IsFalse(prepare(hooks));
			Assert::IsTrue(hooks.empty());
		}

		// SW-COLOUR SCO-C-6 (owner rule: BTB/WTW kept in all cases, every downgrade visible). Contract
		// (sw-colour-spec.md): a refusal that clips BTB/WTW is worded "not kept: <Describe text>" and engages the BtbWtw
		// catalog entry (FallbackCatalog::BtbWtwClip::Refused): Stage::Fallback(true) returns an engaged decision whose
		// reason contains the Describe text while the refusal is in force. The refusals the spec names: HdrMapped,
		// LutUnsupported, and other primaries with more_cases off (SourcePrimaries, OutputPrimaries).
		// Fails at e25669215: BtbWtwClip::Refused does not exist (compile), and the base status reads
		// "not needed: off: ..." with the entry released.
		// Negative controls on the same stage: Fallback(false) (Original pathway) stays released for a refusal; a clean
		// active frame between refusals releases it again ("kept"); the not-needed design exclusion this suite already pins
		// as "not needed:" (SDR source on an HDR PQ output, ExtendedRangeStageStatusTransitionsHookFailureAndReleaseReset
		// case 4) stays "not needed:" and released.
		TEST_METHOD(ExtendedRangeStageRefusalsAreNotKeptAndEngageTheBtbWtwFallback)
		{
			ExtendedRangeStage::Stage stage;
			const std::vector<float> lutData(static_cast<size_t>(2 * 2 * 2 * 3), 0.5f);
			pl_custom_lut conversionLut{};
			conversionLut.signature = 0x5C06;
			conversionLut.size[0] = conversionLut.size[1] = conversionLut.size[2] = 2;
			conversionLut.data = lutData.data();

			struct Refusal
			{
				const char* name;
				ExtendedRange::Reason reason;
				bool moreCases;
				bool dynamicToneMapping;
				pl_color_space source;
				pl_color_space target;
				bool withLut;
			};
			const Refusal refusals[] = {
				{ "HdrMapped (dynamic tone mapping, equal HDR spaces)", ExtendedRange::Reason::HdrMapped, true, true,
					MakeColorSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ), MakeColorSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ), false },
				{ "HdrMapped (BT.2020 PQ source on a P3 PQ output)", ExtendedRange::Reason::HdrMapped, true, false,
					MakeColorSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ), MakeColorSpace(PL_COLOR_PRIM_DISPLAY_P3, PL_COLOR_TRC_PQ), false },
				{ "LutUnsupported (a conversion LUT, not PL_LUT_NORMALIZED)", ExtendedRange::Reason::LutUnsupported, true, false,
					MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22), MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24), true },
				{ "SourcePrimaries (SDR BT.2020 source, more_cases off)", ExtendedRange::Reason::SourcePrimaries, false, false,
					MakeColorSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_GAMMA22), MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24), false },
				{ "OutputPrimaries (SMPTE-C output, more_cases off)", ExtendedRange::Reason::OutputPrimaries, false, false,
					MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22), MakeColorSpace(PL_COLOR_PRIM_BT_601_525, PL_COLOR_TRC_GAMMA24), false },
			};

			for (const Refusal& r : refusals)
			{
				const std::wstring name = W(r.name);
				ExtendedRangeStage::Frame f;
				f.preserve = true;
				f.slotRuns = true;
				f.moreCases = r.moreCases;
				f.hdrDynamicToneMapping = r.dynamicToneMapping;
				f.targetLut = r.withLut ? &conversionLut : nullptr;
				f.targetLutType = r.withLut ? PL_LUT_CONVERSION : PL_LUT_UNKNOWN;
				pl_color_space src = r.source;
				std::vector<const pl_hook*> hooks;
				Assert::IsFalse(stage.Prepare(f, src, r.target, hooks), name.c_str());
				Assert::IsTrue(hooks.empty(), name.c_str());
				Assert::IsTrue(stage.LastDecision().reason == r.reason, (L"precondition (decision): " + name).c_str());

				const std::string describe = ExtendedRange::Describe(stage.LastDecision());
				Assert::AreEqual(std::string("not kept: ") + describe, stage.StatusShown(nullptr),
					(L"SCO-C-6: refusal worded 'not kept: <Describe text>': " + name).c_str());
				const FallbackCatalog::Decision fb = stage.Fallback(true);
				Assert::IsTrue(fb.engaged, (L"SCO-C-6: refusal engages the BTB/WTW entry: " + name).c_str());
				Assert::AreEqual(std::string("BTB/WTW"), fb.id, name.c_str());
				Assert::IsTrue(fb.reason.find(describe) != std::string::npos,
					(L"SCO-C-6: the entry names the refusal (" + W(describe) + L"), got: " + W(fb.reason)).c_str());
				// Negative control: preserve off (Original pathway) promises nothing.
				Assert::IsFalse(stage.Fallback(false).engaged, (L"preserve off: released: " + name).c_str());

				// Negative control: a clean active frame releases the entry again.
				ExtendedRangeStage::Frame clean;
				clean.preserve = true;
				clean.moreCases = true;
				clean.slotRuns = true;
				pl_color_space sdr = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				Assert::IsTrue(stage.Prepare(clean, sdr, MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA24), hooks));
				Assert::IsFalse(stage.Fallback(true).engaged, (L"active again: released after " + name).c_str());
				Assert::AreEqual(std::string("kept (cost not measured yet)"), stage.StatusShown(nullptr));
			}

			// Negative control: the not-needed design exclusion (SDR source on an HDR PQ output) stays released.
			{
				ExtendedRangeStage::Frame f;
				f.preserve = true;
				f.moreCases = true;
				f.slotRuns = true;
				pl_color_space src = MakeColorSpace(PL_COLOR_PRIM_BT_709, PL_COLOR_TRC_GAMMA22);
				std::vector<const pl_hook*> hooks;
				Assert::IsFalse(stage.Prepare(f, src, MakeColorSpace(PL_COLOR_PRIM_BT_2020, PL_COLOR_TRC_PQ), hooks));
				Assert::IsTrue(stage.LastDecision().reason == ExtendedRange::Reason::HdrOutput);
				const std::string status = stage.StatusShown(nullptr);
				Assert::IsTrue(status.find("not needed: ") == 0u, W("not-needed stays 'not needed:', got: " + status).c_str());
				Assert::IsFalse(stage.Fallback(true).engaged, L"not needed: released");
			}
		}
	};
}
