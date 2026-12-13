// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Tests
{
namespace TdV2PhysicsOracle
{
	constexpr double kPi = 3.14159265358979323846;

	struct DetRng
	{
		uint32_t state;
		explicit DetRng(uint32_t seed) : state(seed) {}
		double Uniform()
		{
			state = state * 1664525u + 1013904223u;
			return static_cast<double>(state >> 8) / 16777216.0;
		}
		double Normal()
		{
			const double u1 = (std::max)(1e-12, Uniform());
			return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * Uniform());
		}
	};

	enum class GopRole : uint8_t
	{
		IntraPeak = 0,
		PredPeak = 1,
		BRefMid = 2,
		BLeafValley = 3
	};

	struct PhysicsFrame
	{
		int width = 0;
		int height = 0;
		GopRole role = GopRole::BLeafValley;
		double camDxPx = 0.0;
		double camDyPx = 0.0;
		double fgDxPx = 0.0;
		double fgDyPx = 0.0;
		std::vector<float> cleanLuma10;
		std::vector<float> cleanCb10;
		std::vector<float> cleanCr10;
		std::vector<float> trueGrain10;
		std::vector<float> codedLuma10;
		std::vector<float> codedCb420;
		std::vector<float> codedCr420;
		std::vector<uint8_t> fgMask;
		std::vector<uint8_t> disocclMask;
		std::vector<uint8_t> edgeHaloRing;
		std::vector<uint8_t> detailMask;
	};

	struct OracleMetrics
	{
		double gRec = 0.0;
		double lGhostCodes = 0.0;
		double rRingRatio = 1.0;
		double eGrainRatio = 1.0;

		bool PassesSimultaneousBar() const
		{
			return gRec > 0.10 && lGhostCodes <= 15.0 && rRingRatio <= 1.15 && eGrainRatio >= 0.65;
		}
	};

	inline void EvalContinuousBackground(double u, double v, double& y10, double& cb10, double& cr10)
	{
		double lum = 0.22 + 0.45 * (0.6 * u + 0.4 * v);
		const double edgeDist = (u - 0.24) * 0.8660254 - (v - 0.25) * 0.5;
		if (u < 0.5 && v < 0.5)
			lum += 0.24 * std::tanh(edgeDist * 180.0);
		if (u >= 0.5 && v < 0.5)
		{
			const double lu = (u - 0.5) * 2.0, lv = v * 2.0;
			const double freq = 8.0 + 14.0 * (lu * lu + lv * lv);
			lum += 0.026 * std::sin(2.0 * kPi * freq * lu) * std::cos(2.0 * kPi * 0.85 * freq * lv);
		}
		else if (u < 0.5 && v >= 0.5)
		{
			const double lu = u * 2.0, lv = (v - 0.5) * 2.0;
			lum += 0.020 * (std::sin(2.0 * kPi * 16.0 * lu) + std::cos(2.0 * kPi * 19.0 * lv));
		}
		else
		{
			const double dx = u - 0.75, dy = v - 0.75;
			const double r = std::sqrt(dx * dx + dy * dy);
			if (r > 0.020 && r < 0.22)
				lum += 0.028 * std::cos(16.0 * std::atan2(dy, dx)) * std::exp(-5.0 * r);
		}
		lum = (std::max)(0.0, (std::min)(1.0, lum));
		y10 = 64.0 + 876.0 * lum;
		const double cPhase = std::sin(2.0 * kPi * 18.0 * u) * std::sin(2.0 * kPi * 16.0 * v);
		cb10 = 512.0 + 110.0 * cPhase;
		cr10 = 512.0 - 95.0 * cPhase;
	}

	inline void Dct8x8DeadZoneQuant(double (&blk)[8][8], double qStep, double dzOffset)
	{
		double c[8][8];
		for (int u = 0; u < 8; ++u)
		{
			const double au = (u == 0) ? std::sqrt(1.0 / 8.0) : std::sqrt(2.0 / 8.0);
			for (int x = 0; x < 8; ++x)
				c[u][x] = au * std::cos((kPi / 8.0) * (x + 0.5) * u);
		}
		double tmp[8][8] = {}, coeff[8][8] = {};
		for (int u = 0; u < 8; ++u)
			for (int x = 0; x < 8; ++x)
				for (int y = 0; y < 8; ++y)
					tmp[u][x] += c[u][y] * blk[y][x];
		for (int u = 0; u < 8; ++u)
		{
			for (int v = 0; v < 8; ++v)
			{
				double sum = 0.0;
				for (int x = 0; x < 8; ++x) sum += tmp[u][x] * c[v][x];
				const double step = qStep * (1.0 + 0.45 * ((u + v) / 14.0));
				const double a = std::fabs(sum);
				const double sgn = (sum >= 0.0) ? 1.0 : -1.0;
				const double idx = (u == 0 && v == 0)
					? std::floor(a / step + 0.5)
					: std::floor((std::max)(0.0, a / step - (1.0 - dzOffset)) + 0.5);
				coeff[u][v] = sgn * idx * step;
			}
		}
		double itmp[8][8] = {};
		for (int y = 0; y < 8; ++y)
			for (int v = 0; v < 8; ++v)
				for (int u = 0; u < 8; ++u)
					itmp[y][v] += c[u][y] * coeff[u][v];
		for (int y = 0; y < 8; ++y)
			for (int x = 0; x < 8; ++x)
			{
				double sum = 0.0;
				for (int v = 0; v < 8; ++v) sum += itmp[y][v] * c[v][x];
				blk[y][x] = sum;
			}
	}

	inline std::vector<PhysicsFrame> GenerateHierarchicalGopSequence(
		int width, int height, int numFrames, double qpBase, double grainSigmaCodes, uint32_t seed = 20261210u)
	{
		static const GopRole kPattern[4] = { GopRole::IntraPeak, GopRole::BRefMid, GopRole::BLeafValley, GopRole::BRefMid };
		std::vector<PhysicsFrame> seq(static_cast<size_t>(numFrames));
		for (int t = 0; t < numFrames; ++t)
		{
			PhysicsFrame& f = seq[static_cast<size_t>(t)];
			f.width = width;
			f.height = height;
			f.role = (t == 0) ? GopRole::IntraPeak : ((t % 4 == 0) ? GopRole::PredPeak : kPattern[t % 4]);
			f.camDxPx = 0.375 * t + 0.12 * std::sin(1.3 * t);
			f.camDyPx = -0.250 * t + 0.09 * std::cos(1.7 * t);
			f.fgDxPx = -2.25 * t;
			f.fgDyPx = 1.25 * t;

			const size_t N = static_cast<size_t>(width) * static_cast<size_t>(height);
			f.cleanLuma10.assign(N, 0.0f);
			f.cleanCb10.assign(N, 512.0f);
			f.cleanCr10.assign(N, 512.0f);
			f.trueGrain10.assign(N, 0.0f);
			f.codedLuma10.assign(N, 0.0f);
			f.fgMask.assign(N, 0u);
			f.disocclMask.assign(N, 0u);
			f.edgeHaloRing.assign(N, 0u);
			f.detailMask.assign(N, 0u);

			const double fgCx = 0.62 * width + f.fgDxPx, fgCy = 0.44 * height + f.fgDyPx;
			const double fgRx = 0.09 * width, fgRy = 0.11 * height;
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					double yAcc = 0.0, cbAcc = 0.0, crAcc = 0.0;
					int fgHits = 0;
					for (int sy = 0; sy < 4; ++sy)
					{
						for (int sx = 0; sx < 4; ++sx)
						{
							const double px = x + (sx + 0.5) * 0.25, py = y + (sy + 0.5) * 0.25;
							const double ex = (px - fgCx) / fgRx, ey = (py - fgCy) / fgRy;
							if (ex * ex + ey * ey <= 1.0)
							{
								++fgHits;
								yAcc += 680.0 + 75.0 * std::cos(0.45 * (px - fgCx)) * std::sin(0.45 * (py - fgCy));
								cbAcc += 430.0;
								crAcc += 610.0;
							}
							else
							{
								double yv, cbv, crv;
								EvalContinuousBackground((px - f.camDxPx) / width, (py - f.camDyPx) / height, yv, cbv, crv);
								yAcc += yv; cbAcc += cbv; crAcc += crv;
							}
						}
					}
					const size_t idx = static_cast<size_t>(y) * width + x;
					f.cleanLuma10[idx] = static_cast<float>(yAcc / 16.0);
					f.cleanCb10[idx] = static_cast<float>(cbAcc / 16.0);
					f.cleanCr10[idx] = static_cast<float>(crAcc / 16.0);
					f.fgMask[idx] = (fgHits >= 8) ? 1u : 0u;

					const double ex0 = (x + 0.5 - fgCx) / (fgRx + 5.0), ey0 = (y + 0.5 - fgCy) / (fgRy + 5.0);
					const double exIn = (x + 0.5 - fgCx) / (std::max)(1.0, fgRx - 4.0);
					const double eyIn = (y + 0.5 - fgCy) / (std::max)(1.0, fgRy - 4.0);
					if (ex0 * ex0 + ey0 * ey0 <= 1.0 && exIn * exIn + eyIn * eyIn >= 1.0)
						f.disocclMask[idx] = 1u;

					const double u0 = (x + 0.5 - f.camDxPx) / width, v0 = (y + 0.5 - f.camDyPx) / height;
					const double edgeDistPx = std::fabs(((u0 - 0.24) * 0.8660254 - (v0 - 0.25) * 0.5) * width);
					if (u0 < 0.48 && v0 < 0.48 && edgeDistPx >= 1.0 && edgeDistPx <= 4.5)
						f.edgeHaloRing[idx] = 1u;
					if (!f.fgMask[idx] && !f.disocclMask[idx] && (u0 >= 0.52 || v0 >= 0.52))
						f.detailMask[idx] = 1u;
				}
			}

			f.codedLuma10 = f.cleanLuma10;
			double dQp = -8.0, dz = 1.0 / 6.0;
			if (f.role == GopRole::PredPeak) { dQp = -7.0; dz = 0.20; }
			else if (f.role == GopRole::BRefMid) { dQp = 2.0; dz = 1.0 / 3.0; }
			else if (f.role == GopRole::BLeafValley) { dQp = 5.0; dz = 1.0 / 3.0; }
			const double baseStep10 = 4.0 * std::pow(2.0, ((qpBase + dQp) - 12.0) / 6.0);

			for (int by = 0; by + 8 <= height; by += 8)
			{
				for (int bx = 0; bx + 8 <= width; bx += 8)
				{
					double blk[8][8], mean = 0.0, mean2 = 0.0;
					for (int yy = 0; yy < 8; ++yy)
						for (int xx = 0; xx < 8; ++xx)
						{
							const double v = f.codedLuma10[static_cast<size_t>(by + yy) * width + (bx + xx)];
							blk[yy][xx] = v; mean += v; mean2 += v * v;
						}
					mean /= 64.0;
					const double var = (std::max)(0.0, mean2 / 64.0 - mean * mean);
					Dct8x8DeadZoneQuant(blk, baseStep10 * std::pow((std::max)(16.0, var) / 144.0, 0.125), dz);
					for (int yy = 0; yy < 8; ++yy)
						for (int xx = 0; xx < 8; ++xx)
							f.codedLuma10[static_cast<size_t>(by + yy) * width + (bx + xx)] =
								static_cast<float>(blk[yy][xx]);
				}
			}

			// Surviving post-decode film grain / synthesized FGS grain present on the received frame (P10 clean/grain split invariant).
			DetRng rng(seed + static_cast<uint32_t>(t) * 2654435761u);
			const double rho = 0.42, drive = grainSigmaCodes * std::sqrt(1.0 - rho * rho);
			for (int y = 0; y < height; ++y)
			{
				double prev = 0.0;
				for (int x = 0; x < width; ++x)
				{
					prev = rho * prev + drive * rng.Normal();
					const size_t idx = static_cast<size_t>(y) * width + x;
					f.trueGrain10[idx] = static_cast<float>(prev);
					const double rec = std::floor(static_cast<double>(f.codedLuma10[idx]) + prev + 0.5);
					f.codedLuma10[idx] = static_cast<float>((std::max)(64.0, (std::min)(940.0, rec)));
				}
			}

			const int cw = width / 2;
			const int ch = height / 2;
			f.codedCb420.assign(static_cast<size_t>(cw * ch), 512.0f);
			f.codedCr420.assign(static_cast<size_t>(cw * ch), 512.0f);
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t i00 = static_cast<size_t>(2 * cy) * width + static_cast<size_t>(2 * cx);
					const size_t i10 = i00 + 1u;
					const size_t i01 = i00 + static_cast<size_t>(width);
					const size_t i11 = i01 + 1u;
					f.codedCb420[static_cast<size_t>(cy * cw + cx)] =
						0.25f * (f.cleanCb10[i00] + f.cleanCb10[i10] + f.cleanCb10[i01] + f.cleanCb10[i11]);
					f.codedCr420[static_cast<size_t>(cy * cw + cx)] =
						0.25f * (f.cleanCr10[i00] + f.cleanCr10[i10] + f.cleanCr10[i01] + f.cleanCr10[i11]);
				}
			}
		}
		return seq;
	}

	inline OracleMetrics EvaluateNonCircularOracle(const PhysicsFrame& f, const std::vector<float>& outLuma10)
	{
		OracleMetrics m;
		double mseOut = 0.0, mseIn = 0.0, haloOut = 0.0, haloIn = 0.0, gDotOut = 0.0, gVarTrue = 0.0;
		size_t nDetail = 0;
		std::vector<double> disocclExcess;
		for (size_t i = 0; i < f.cleanLuma10.size(); ++i)
		{
			const double cg = static_cast<double>(f.cleanLuma10[i]) + f.trueGrain10[i];
			const double eo = static_cast<double>(outLuma10[i]) - cg;
			const double ei = static_cast<double>(f.codedLuma10[i]) - cg;
			if (f.detailMask[i])
			{
				mseOut += eo * eo; mseIn += ei * ei;
				const double rg = static_cast<double>(outLuma10[i]) - f.cleanLuma10[i];
				gDotOut += rg * static_cast<double>(f.trueGrain10[i]);
				gVarTrue += static_cast<double>(f.trueGrain10[i]) * f.trueGrain10[i];
				++nDetail;
			}
			if (f.disocclMask[i])
				disocclExcess.push_back(std::fabs(static_cast<double>(outLuma10[i]) - f.cleanLuma10[i]) -
				                        std::fabs(static_cast<double>(f.codedLuma10[i]) - f.cleanLuma10[i]));
			if (f.edgeHaloRing[i])
			{
				const double ho = static_cast<double>(outLuma10[i]) - f.cleanLuma10[i];
				const double hi = static_cast<double>(f.codedLuma10[i]) - f.cleanLuma10[i];
				haloOut += ho * ho; haloIn += hi * hi;
			}
		}
		if (nDetail > 0 && mseIn > 1e-9) m.gRec = 1.0 - (mseOut / mseIn);
		if (nDetail > 0 && gVarTrue > 1e-9) m.eGrainRatio = (std::max)(0.0, gDotOut) / gVarTrue;
		if (haloIn > 1e-9) m.rRingRatio = haloOut / haloIn;
		if (!disocclExcess.empty())
		{
			std::sort(disocclExcess.begin(), disocclExcess.end());
			m.lGhostCodes = disocclExcess[(std::min)(disocclExcess.size() - 1, (disocclExcess.size() * 99) / 100)];
		}
		return m;
	}
} // namespace TdV2PhysicsOracle
} // namespace Tests
