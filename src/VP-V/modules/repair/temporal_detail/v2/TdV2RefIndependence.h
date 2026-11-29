// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 - blind reference-independence score (TD-ROLES2, brief F2, 2026-11-29).
//
// Read-only scoring interface for the reference selector (package K): given the candidates' per-cell, per-band difference
// statistics against the current frame, it ranks the candidates by how much NEW (independent) error information each one
// brings, without the master. No state, no selector policy, no engine call sites: the selector calls it on statistics it
// already has.
//
// Model. Per band b and cell, d_k = X - W(ref_k) (X = the current grain-free picture, W = the warp to the current frame),
// G_jk = E[d_j d_k] over the cell's pixels. With e_0 = X - T (the current frame's own error vs the unknown truth T) and
// e_k = W(ref_k) - T: G_jk = E[e_0^2] - E[e_0 e_j] - E[e_0 e_k] + E[e_j e_k]. When the errors of j, k and the current frame
// are mutually independent, G_jk (j != k) = E[e_0^2]: the three-cornered hat. The import a candidate allows is set by
// c_j = E[e_0 d_j] = E[e_0^2] - E[e_0 e_j]; the hat estimates it from the OTHER candidates, c_j ~ hat_j = robust mean over
// k != j of G_jk. A candidate whose error is correlated with the current frame's has a small c_j relative to G_jj and earns
// little; one with independent error earns 2 w c - w^2 G_jj at w = clip(c / G_jj, 0, 1).
// Greedy blind selection: the same convex per-cell solve (SolveConvexWeights, ActiveSetExact) as the engine, with the hat
// c vector, maximised over the subset, one candidate at a time.
//
// Header-only, C++14/17, no Windows headers.
#pragma once

#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace TdV2
{
	namespace RefIndependence
	{
		// How hat_j pools G_jk over the other candidates k. Mean: the classic hat. Median: robust to one partner whose error is
		// shared with j (adjacent B-frames predicted from the same references).
		enum class HatPool { Mean = 0, Median = 1 };

		// One band of one cell: n x n Gram of the candidates' differences (row-major), the cell's pixel count.
		struct CellGram
		{
			const double* G = nullptr; // sums (not means) of d_j d_k over the cell's pixels, n x n row-major
			int n = 0;
			double pixels = 0.0;
		};

		// Minimum pixels per cell for a cell to vote (the engine's oracle floor: 16 px).
		constexpr double kMinCellPixels = 16.0;

		// hat_j of one cell (a mean value, >= 0), or 0 when no partner is available.
		inline double HatC(const CellGram& g, int j, HatPool pool)
		{
			if (g.n < 2 || g.G == nullptr || !(g.pixels > 0.0)) return 0.0;
			double v[kMaxBlendRefs * 4];
			int m = 0;
			std::vector<double> big;
			double* buf = v;
			if (g.n - 1 > static_cast<int>(sizeof(v) / sizeof(v[0]))) { big.resize(static_cast<size_t>(g.n)); buf = big.data(); }
			for (int k = 0; k < g.n; ++k) if (k != j) buf[m++] = g.G[static_cast<size_t>(j) * g.n + k] / g.pixels;
			double h = 0.0;
			if (pool == HatPool::Median)
			{
				std::nth_element(buf, buf + m / 2, buf + m);
				h = buf[m / 2];
				if ((m & 1) == 0)
				{
					const double hi = h;
					const double lo = *std::max_element(buf, buf + m / 2);
					h = 0.5 * (lo + hi);
				}
			}
			else
			{
				for (int q = 0; q < m; ++q) h += buf[q];
				h /= m;
			}
			return (std::isfinite(h) && h > 0.0) ? h : 0.0;
		}

		// Blind single-candidate gain of one cell, in squared code units x pixels (the SSE reduction the hat predicts).
		inline double SingleGain(const CellGram& g, int j, HatPool pool)
		{
			if (g.pixels < kMinCellPixels) return 0.0;
			const double gjj = g.G[static_cast<size_t>(j) * g.n + j] / g.pixels;
			const double c = HatC(g, j, pool);
			if (!(gjj > 0.0) || !(c > 0.0)) return 0.0;
			const double w = (std::min)(1.0, c / gjj);
			return (2.0 * w * c - w * w * gjj) * g.pixels;
		}

		// Blind gain of a subset S (indices into the candidates, |S| <= kMaxBlendRefs) on one cell: the engine's convex solve with
		// c = hat (computed over ALL candidates, not only S, so a subset's partners still inform its c).
		inline double SubsetGain(const CellGram& g, const int* S, int k, HatPool pool)
		{
			if (g.pixels < kMinCellPixels || k <= 0 || k > kMaxBlendRefs) return 0.0;
			double Cm[kMaxBlendRefs][kMaxBlendRefs] = {}, cm[kMaxBlendRefs] = {};
			for (int i = 0; i < k; ++i)
			{
				cm[i] = HatC(g, S[i], pool);
				for (int q = 0; q < k; ++q) Cm[i][q] = g.G[static_cast<size_t>(S[i]) * g.n + S[q]] / g.pixels;
			}
			const BlendSolveResult r = SolveConvexWeights(Cm, cm, k, kDefaultTraceRegScale, nullptr, SolverMode::ActiveSetExact);
			if (r.nonFiniteClosed || r.singular) return 0.0;
			double lin = 0.0, quad = 0.0;
			for (int i = 0; i < k; ++i)
			{
				lin += r.weights[i] * cm[i];
				for (int q = 0; q < k; ++q) quad += r.weights[i] * Cm[i][q] * r.weights[q];
			}
			const double gain = (2.0 * lin - quad) * g.pixels;
			return std::isfinite(gain) ? gain : 0.0;
		}

		// Greedy blind order of up to kMax candidates over a set of cells (every band's cells in one list). Returns the chosen
		// candidate indices in order; stops early when no candidate adds a positive blind gain.
		inline std::vector<int> GreedyOrder(const std::vector<CellGram>& cells, int nCand, int kMax, HatPool pool,
		                                    std::vector<double>* stepGain = nullptr)
		{
			std::vector<int> S;
			kMax = (std::min)(kMax, (std::min)(nCand, static_cast<int>(kMaxBlendRefs)));
			double prev = 0.0;
			for (int step = 0; step < kMax; ++step)
			{
				int best = -1;
				double bestG = prev;
				for (int c = 0; c < nCand; ++c)
				{
					if (std::find(S.begin(), S.end(), c) != S.end()) continue;
					int T[kMaxBlendRefs];
					for (size_t i = 0; i < S.size(); ++i) T[i] = S[i];
					T[S.size()] = c;
					double g = 0.0;
					for (const CellGram& cg : cells) g += SubsetGain(cg, T, static_cast<int>(S.size()) + 1, pool);
					if (g > bestG) { bestG = g; best = c; }
				}
				if (best < 0) break;
				S.push_back(best);
				prev = bestG;
				if (stepGain != nullptr) stepGain->push_back(bestG);
			}
			return S;
		}
	} // namespace RefIndependence
} // namespace TdV2
